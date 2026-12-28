#include "sync_system/PlateSyncComponent.h"

#include "Components/SceneCaptureComponent2D.h"
#include "Engine/Engine.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Features/IModularFeatures.h"
#include "GameFramework/Actor.h"
#include "ILiveLinkClient.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Misc/App.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "Roles/LiveLinkTransformRole.h"
#include "Roles/LiveLinkTransformTypes.h"
#include "TextureResource.h"

#include "ZEDLiveLinkSyncSubsystem.h"

#include <Objects/Media/NDIMediaReceiver.h>

DEFINE_LOG_CATEGORY(LogPlateSync);

namespace
{
    // The NDI timecode of a depth frame counts units of 100 ns.
    constexpr double TicksPerSecond = 1.0e7;
    constexpr double TicksPerMillisecond = 1.0e4;

    // A wanted moment that is newer than the newest depth frame by more than
    // half a frame at 30 fps means that the depth map arrived too late.
    constexpr int64 LateTolerance = 166667;

    void CopyDepth(FRHICommandListImmediate& RHICmdList, FRHITexture* Source, FRHITexture* Target)
    {
        RHICmdList.Transition(FRHITransitionInfo(Source, ERHIAccess::Unknown, ERHIAccess::CopySrc));
        RHICmdList.Transition(FRHITransitionInfo(Target, ERHIAccess::Unknown, ERHIAccess::CopyDest));
        RHICmdList.CopyTexture(Source, Target, FRHICopyTextureInfo());
        RHICmdList.Transition(FRHITransitionInfo(Source, ERHIAccess::CopySrc, ERHIAccess::SRVMask));
        RHICmdList.Transition(FRHITransitionInfo(Target, ERHIAccess::CopyDest, ERHIAccess::SRVMask));
    }

    ILiveLinkClient* GetLiveLinkClient()
    {
        IModularFeatures& Features = IModularFeatures::Get();
        return Features.IsModularFeatureAvailable(ILiveLinkClient::ModularFeatureName)
            ? &Features.GetModularFeature<ILiveLinkClient>(ILiveLinkClient::ModularFeatureName)
            : nullptr;
    }

    const UZEDLiveLinkSyncSubsystem* GetClock()
    {
        const UZEDLiveLinkSyncSubsystem* Clock = GEngine ? GEngine->GetEngineSubsystem<UZEDLiveLinkSyncSubsystem>() : nullptr;
        return Clock && Clock->bClockSynced ? Clock : nullptr;
    }

    bool ReadPose(const FLiveLinkSubjectFrameData& Frame, FTransform& OutPose)
    {
        const FLiveLinkTransformFrameData* Data = Frame.FrameData.Cast<FLiveLinkTransformFrameData>();
        if (!Data)
        {
            return false;
        }
        OutPose = Data->Transform;
        return true;
    }
}

/** Depth frames and their capture times. The members of the first group are used
 *  on the render thread only, the statistics are guarded by StatsLock. */
struct FDepthHistory
{
    int64 LatestTimecode = 0;
    int64 LastStored = 0;
    int32 Next = 0;
    TArray<int64> Times;
    TArray<FTextureRHIRef> Textures;
    FDelegateHandle CaptureHandle;

    FCriticalSection StatsLock;
    bool bFormatMismatch = false;
    int32 Frames = 0;
    int32 LateFrames = 0;
    double AgeSum = 0.0;
    double AgeMax = 0.0;
    double ErrorSum = 0.0;
    double ErrorMax = 0.0;
};

UPlateSyncComponent::UPlateSyncComponent()
{
    PrimaryComponentTick.bCanEverTick = true;
    // After every actor has moved, so that the pose of this frame is final.
    PrimaryComponentTick.TickGroup = TG_PostUpdateWork;
}

double UPlateSyncComponent::WantedTime() const
{
    // LiveLink evaluates against the same clock.
    return FApp::GetCurrentTime() - PlateDelay_ms / 1000.0;
}

// -----------------------------------------------------------------------------
// Depth
// -----------------------------------------------------------------------------

void UPlateSyncComponent::InitialiseDepth(FIntPoint Size)
{
    if (!DepthReceiver || !LiveDepthTexture)
    {
        UE_LOG(LogPlateSync, Error, TEXT("Assign DepthReceiver and LiveDepthTexture. The depth map is not synchronised."));
        return;
    }

    // Same pixel format and sRGB flag as the texture of the NDI receiver, so a
    // shader reads the same values from both. White is the code for "no depth".
    SyncedDepth = UKismetRenderingLibrary::CreateRenderTarget2D(this, Size.X, Size.Y, RTF_RGBA8_SRGB, FLinearColor::White, false);
    if (!SyncedDepth)
    {
        UE_LOG(LogPlateSync, Error, TEXT("The render target for the synchronised depth map could not be created."));
        return;
    }

    History = MakeShared<FDepthHistory, ESPMode::ThreadSafe>();
    History->Times.Init(0, HistorySize);
    History->Textures.SetNum(HistorySize);

    // The receiver sends its event on the render thread, so the listener is
    // added there as well.
    UNDIMediaReceiver* Receiver = DepthReceiver;
    TSharedPtr<FDepthHistory, ESPMode::ThreadSafe> State = History;
    ENQUEUE_RENDER_COMMAND(PlateSync_AddListener)([Receiver, State](FRHICommandListImmediate&)
    {
        State->CaptureHandle = Receiver->OnNDIReceiverVideoCaptureEvent.AddLambda(
            [State](UNDIMediaReceiver*, const NDIlib_video_frame_v2_t& Frame)
            {
                State->LatestTimecode = Frame.timecode;
            });
    });
}

void UPlateSyncComponent::UpdateDepth()
{
    if (!History.IsValid() || !LiveDepthTexture || !SyncedDepth)
    {
        return;
    }

    // The capture times use the clock of the Jetson, so the wanted moment is
    // converted to that clock.
    const UZEDLiveLinkSyncSubsystem* Clock = GetClock();
    const double Offset = Clock ? Clock->ClockOffsetSeconds : 0.0;
    const int64 Now = static_cast<int64>((FApp::GetCurrentTime() + Offset) * TicksPerSecond);
    const int64 Wanted = static_cast<int64>((WantedTime() + DepthTrim_ms / 1000.0 + Offset) * TicksPerSecond);
    const bool bSelect = bSyncDepth && Clock != nullptr;
    const bool bClock = Clock != nullptr;

    FTextureResource* Live = LiveDepthTexture->GetResource();
    FTextureRenderTargetResource* Synced = SyncedDepth->GameThread_GetRenderTargetResource();
    if (!Live || !Synced)
    {
        return;
    }

    TSharedPtr<FDepthHistory, ESPMode::ThreadSafe> State = History;
    ENQUEUE_RENDER_COMMAND(PlateSync_SelectDepth)(
        [State, Live, Synced, Now, Wanted, bSelect, bClock](FRHICommandListImmediate& RHICmdList)
        {
            // The receiver updates its texture and the timecode together at the
            // end of a rendered frame, so both belong to the same depth frame.
            const int64 Time = State->LatestTimecode;
            FRHITexture* Source = Live->TextureRHI;
            FRHITexture* Target = Synced->GetRenderTargetTexture();
            if (Time <= 0 || !Source || !Target)
            {
                return;
            }

            // A direct copy needs equal textures.
            const ETextureCreateFlags SourceSRGB = Source->GetFlags() & ETextureCreateFlags::SRGB;
            const bool bMismatch = Source->GetSizeXY() != Target->GetSizeXY()
                || Source->GetFormat() != Target->GetFormat()
                || SourceSRGB != (Target->GetFlags() & ETextureCreateFlags::SRGB);
            {
                FScopeLock Lock(&State->StatsLock);
                State->bFormatMismatch = bMismatch;
            }
            if (bMismatch)
            {
                return;
            }

            const int32 Count = State->Times.Num();
            if (Time < State->LastStored)
            {
                // The stream or its clock was restarted.
                State->Times.Init(0, Count);
            }
            if (Time != State->LastStored)
            {
                FTextureRHIRef& Slot = State->Textures[State->Next];
                if (!Slot.IsValid())
                {
                    const FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(TEXT("PlateSyncDepth"))
                        .SetExtent(Source->GetSizeXY())
                        .SetFormat(Source->GetFormat())
                        .SetFlags(ETextureCreateFlags::ShaderResource | SourceSRGB);
                    Slot = RHICreateTexture(Desc);
                }
                CopyDepth(RHICmdList, Source, Slot);
                State->Times[State->Next] = Time;
                State->LastStored = Time;
                State->Next = (State->Next + 1) % Count;
            }

            int32 Best = INDEX_NONE;
            if (bSelect)
            {
                for (int32 i = 0; i < Count; ++i)
                {
                    if (State->Times[i] > 0
                        && (Best == INDEX_NONE || FMath::Abs(State->Times[i] - Wanted) < FMath::Abs(State->Times[Best] - Wanted)))
                    {
                        Best = i;
                    }
                }
            }
            if (Best == INDEX_NONE)
            {
                CopyDepth(RHICmdList, Source, Target);
            }
            else
            {
                CopyDepth(RHICmdList, State->Textures[Best], Target);
            }

            if (bClock)
            {
                const int64 ShownTime = Best == INDEX_NONE ? State->LastStored : State->Times[Best];
                const double Age = (Now - State->LastStored) / TicksPerMillisecond;
                const double Error = FMath::Abs(ShownTime - Wanted) / TicksPerMillisecond;
                FScopeLock Lock(&State->StatsLock);
                ++State->Frames;
                State->LateFrames += Wanted > State->LastStored + LateTolerance ? 1 : 0;
                State->AgeSum += Age;
                State->AgeMax = FMath::Max(State->AgeMax, Age);
                State->ErrorSum += Error;
                State->ErrorMax = FMath::Max(State->ErrorMax, Error);
            }
        });
}

// -----------------------------------------------------------------------------
// CG layer
// -----------------------------------------------------------------------------

void UPlateSyncComponent::SetSceneCaptures(const TArray<USceneCaptureComponent2D*>& InCaptures)
{
    ResetSceneCaptures();
    Captures.Reset();
    for (USceneCaptureComponent2D* Capture : InCaptures)
    {
        if (Capture)
        {
            FCaptureEntry& Entry = Captures.AddDefaulted_GetRef();
            Entry.Component = Capture;
            Entry.Relative = Capture->GetRelativeTransform();
        }
    }
}

void UPlateSyncComponent::ResetSceneCaptures()
{
    if (!bCapturesMoved)
    {
        return;
    }
    for (const FCaptureEntry& Entry : Captures)
    {
        if (USceneCaptureComponent2D* Capture = Entry.Component.Get())
        {
            Capture->SetRelativeTransform(Entry.Relative);
        }
    }
    bCapturesMoved = false;
}

void UPlateSyncComponent::UpdateSceneCaptures()
{
    bLastPoseValid = false;
    ILiveLinkClient* Client = GetLiveLinkClient();
    if (!bSyncCG || !TrackerAnchor || !Client || !GetClock())
    {
        ResetSceneCaptures();
        return;
    }

    FLiveLinkSubjectFrameData Frame;
    FTransform PoseNow;
    FTransform PoseWanted;
    if (!Client->EvaluateFrame_AnyThread(TrackingSubject, ULiveLinkTransformRole::StaticClass(), Frame)
        || !ReadPose(Frame, PoseNow)
        || !Client->EvaluateFrameAtWorldTime_AnyThread(TrackingSubject, WantedTime(), ULiveLinkTransformRole::StaticClass(), Frame)
        || !ReadPose(Frame, PoseWanted))
    {
        ResetSceneCaptures();
        return;
    }
    bLastPoseValid = true;

    // The anchor is the tracked pose placed in the level: Anchor = Pose * Stage.
    // Stage follows from the values of this frame, so the anchor of the wanted
    // moment is PoseWanted * Stage, independent of how the level is built.
    const FTransform Anchor = TrackerAnchor->GetActorTransform();
    const FTransform Stage = PoseNow.Inverse() * Anchor;
    const FTransform AnchorWanted = PoseWanted * Stage;

    for (const FCaptureEntry& Entry : Captures)
    {
        USceneCaptureComponent2D* Capture = Entry.Component.Get();
        if (!Capture)
        {
            continue;
        }
        const USceneComponent* Parent = Capture->GetAttachParent();
        const FTransform World = Parent
            ? Entry.Relative * Parent->GetSocketTransform(Capture->GetAttachSocketName())
            : Entry.Relative;
        Capture->SetWorldTransform(World.GetRelativeTransform(Anchor) * AnchorWanted);
    }
    bCapturesMoved = true;
}

// -----------------------------------------------------------------------------
// Component
// -----------------------------------------------------------------------------

void UPlateSyncComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);
    UpdateSceneCaptures();
    LogStatus();
}

void UPlateSyncComponent::LogStatus()
{
    const double Time = FApp::GetCurrentTime();
    if (LogInterval_s <= 0.0f || Time - LastLogTime < LogInterval_s)
    {
        return;
    }
    LastLogTime = Time;

    const UZEDLiveLinkSyncSubsystem* Clock = GetClock();
    if (!Clock)
    {
        UE_LOG(LogPlateSync, Warning, TEXT("No clock offset yet. Depth and CG use the newest data. Check that the clock responder runs on the Jetson."));
        return;
    }

    int32 Frames = 0;
    int32 Late = 0;
    bool bMismatch = false;
    double AgeMean = 0.0, AgeMax = 0.0, ErrorMean = 0.0, ErrorMax = 0.0;
    if (History.IsValid())
    {
        FScopeLock Lock(&History->StatsLock);
        Frames = History->Frames;
        Late = History->LateFrames;
        bMismatch = History->bFormatMismatch;
        AgeMean = Frames ? History->AgeSum / Frames : 0.0;
        AgeMax = History->AgeMax;
        ErrorMean = Frames ? History->ErrorSum / Frames : 0.0;
        ErrorMax = History->ErrorMax;
        History->Frames = History->LateFrames = 0;
        History->AgeSum = History->AgeMax = History->ErrorSum = History->ErrorMax = 0.0;
    }

    if (bMismatch)
    {
        UE_LOG(LogPlateSync, Error, TEXT("LiveDepthTexture does not have the expected size (ImageWidth x ImageHeight) or format (8-bit BGRA, sRGB). The depth map is not updated."));
    }
    else if (History.IsValid() && Frames == 0)
    {
        UE_LOG(LogPlateSync, Warning, TEXT("No capture times from the depth receiver. Check that DepthReceiver is the receiver used by the level."));
    }
    UE_LOG(LogPlateSync, Log,
        TEXT("Plate delay %.0f ms | newest depth is %.0f ms old (max %.0f) | depth %s, off by %.1f ms (max %.1f), too late %d of %d | tracking arrives after %.0f ms | CG %s, %d captures"),
        PlateDelay_ms, AgeMean, AgeMax,
        bSyncDepth ? TEXT("synced") : TEXT("newest"), ErrorMean, ErrorMax, Late, Frames,
        Clock->TrackingPacketAgeMs,
        !bSyncCG ? TEXT("newest") : bLastPoseValid ? TEXT("synced") : TEXT("NOT SYNCED (check TrackingSubject and TrackerAnchor)"),
        Captures.Num());
}

void UPlateSyncComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    ResetSceneCaptures();
    if (History.IsValid() && DepthReceiver)
    {
        UNDIMediaReceiver* Receiver = DepthReceiver;
        TSharedPtr<FDepthHistory, ESPMode::ThreadSafe> State = History;
        ENQUEUE_RENDER_COMMAND(PlateSync_RemoveListener)([Receiver, State](FRHICommandListImmediate&)
        {
            Receiver->OnNDIReceiverVideoCaptureEvent.Remove(State->CaptureHandle);
        });
        FlushRenderingCommands();
    }
    History.Reset();
    Super::EndPlay(EndPlayReason);
}
