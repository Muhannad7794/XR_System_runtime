#include "sync_system/PlateSyncComponent.h"

#include "Components/SceneCaptureComponent2D.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Features/IModularFeatures.h"
#include "GameFramework/Actor.h"
#include "ILiveLinkClient.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "LiveLinkSourceSettings.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/App.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "Roles/LiveLinkTransformRole.h"
#include "Roles/LiveLinkTransformTypes.h"
#include "TextureResource.h"

#include "AdaptiveSmoothingComponent.h"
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

    // Larger movements between a depth frame and its plate image are not real.
    // They occur when the tracking corrects its position in one step.
    constexpr double MaxMotion_cm = 50.0;
    constexpr double MaxMotion_deg = 30.0;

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

    /** LiveLink subtracts these offsets from every requested time. The clock
    *  offset is the mean arrival delay of the poses. The poses are labelled with
    *  their capture time, so this delay must not be subtracted a second time. */
    double GetLiveLinkOffset(const ILiveLinkClient& Client, const FLiveLinkSubjectName& Subject)
    {
        for (const FLiveLinkSubjectKey& Key : Client.GetSubjects(false, false))
        {
            if (Key.SubjectName.Name == Subject.Name)
            {
                const ULiveLinkSourceSettings* Settings = Client.GetSourceSettings(Key.Source);
                return Settings
                    ? Settings->BufferSettings.EngineTimeOffset + Settings->BufferSettings.EngineTimeClockOffset
                    : 0.0;
            }
        }
        return 0.0;
    }
}

/** Depth frames and their capture times. The members of the first group are used
 *  on the render thread only, the second group is guarded by Lock. */
struct FDepthHistory
{
    int64 LastStored = 0;
    int32 Next = 0;
    TArray<FTextureRHIRef> Textures;
    FDelegateHandle CaptureHandle;

    FCriticalSection Lock;
    int64 LatestTimecode = 0;
    TArray<int64> Times;
    int32 Received = 0;
    bool bFormatMismatch = false;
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
                FScopeLock Lock(&State->Lock);
                State->Received += Frame.timecode != State->LatestTimecode ? 1 : 0;
                State->LatestTimecode = Frame.timecode;
            });
    });
}

void UPlateSyncComponent::UpdateDepth()
{
    DepthCameraMotion = FTransform::Identity;
    if (!History.IsValid() || !LiveDepthTexture || !SyncedDepth)
    {
        return;
    }

    FTextureResource* Live = LiveDepthTexture->GetResource();
    FTextureRenderTargetResource* Synced = SyncedDepth->GameThread_GetRenderTargetResource();
    if (!Live || !Synced)
    {
        return;
    }

    // The capture times use the clock of the depth computer, so the wanted moment
    // is converted to that clock.
    const UZEDLiveLinkSyncSubsystem* Clock = GetClock();
    const double Offset = Clock ? Clock->ClockOffsetSeconds : 0.0;
    const int64 Now = static_cast<int64>((FApp::GetCurrentTime() + Offset) * TicksPerSecond);
    const int64 Wanted = static_cast<int64>((WantedTime() + DepthTrim_ms / 1000.0 + Offset) * TicksPerSecond);

    // The frame is selected here and not on the render thread, because the camera
    // movement has to be calculated for exactly the frame that is shown.
    int64 Newest = 0;
    int64 Selected = 0;
    {
        FScopeLock Lock(&History->Lock);
        Newest = History->LatestTimecode;
        Selected = Newest;
        if (bSyncDepth && Clock)
        {
            for (const int64 Time : History->Times)
            {
                if (Time > 0 && FMath::Abs(Time - Wanted) < FMath::Abs(Selected - Wanted))
                {
                    Selected = Time;
                }
            }
        }
    }

    if (Clock && Selected > 0)
    {
        // DepthTrim_ms describes by how much the time label of a depth frame is
        // later than its content.
        UpdateDepthCameraMotion(Selected / TicksPerSecond - Offset - DepthTrim_ms / 1000.0);

        const double Age = (Now - Newest) / TicksPerMillisecond;
        const double Error = FMath::Abs(Selected - Wanted) / TicksPerMillisecond;
        ++Statistics.Frames;
        Statistics.LateFrames += Wanted > Newest + LateTolerance ? 1 : 0;
        Statistics.AgeSum += Age;
        Statistics.AgeMax = FMath::Max(Statistics.AgeMax, Age);
        Statistics.ErrorSum += Error;
        Statistics.ErrorMax = FMath::Max(Statistics.ErrorMax, Error);
    }

    TSharedPtr<FDepthHistory, ESPMode::ThreadSafe> State = History;
    ENQUEUE_RENDER_COMMAND(PlateSync_ShowDepth)(
        [State, Live, Synced, Selected](FRHICommandListImmediate& RHICmdList)
        {
            // The receiver updates its texture and the timecode together at the
            // end of a rendered frame, so both belong to the same depth frame.
            FScopeLock Lock(&State->Lock);
            const int64 Time = State->LatestTimecode;
            FRHITexture* Source = Live->TextureRHI;
            FRHITexture* Target = Synced->GetRenderTargetTexture();
            if (Time <= 0 || !Source || !Target)
            {
                return;
            }

            // A direct copy needs equal textures.
            const ETextureCreateFlags SourceSRGB = Source->GetFlags() & ETextureCreateFlags::SRGB;
            State->bFormatMismatch = Source->GetSizeXY() != Target->GetSizeXY()
                || Source->GetFormat() != Target->GetFormat()
                || SourceSRGB != (Target->GetFlags() & ETextureCreateFlags::SRGB);
            if (State->bFormatMismatch)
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

            const int32 Index = Selected > 0 ? State->Times.Find(Selected) : INDEX_NONE;
            if (Index == INDEX_NONE)
            {
                CopyDepth(RHICmdList, Source, Target);
            }
            else
            {
                CopyDepth(RHICmdList, State->Textures[Index], Target);
            }
        });
}

bool UPlateSyncComponent::GetPoseAt(double Time, FTransform& OutPose) const
{
    ILiveLinkClient* Client = GetLiveLinkClient();
    if (!Client)
    {
        return false;
    }

    // Cancels the offsets that LiveLink subtracts from the requested time.
    const double RequestTime = Time + GetLiveLinkOffset(*Client, TrackingSubject);
    FLiveLinkSubjectFrameData Frame;
    return Client->EvaluateFrameAtWorldTime_AnyThread(TrackingSubject, RequestTime, ULiveLinkTransformRole::StaticClass(), Frame)
        && ReadPose(Frame, OutPose);
}

void UPlateSyncComponent::UpdateDepthCameraMotion(double DepthTime)
{
    if (!bCorrectCameraMotion)
    {
        return;
    }

    FTransform PoseAtDepth;
    FTransform PoseAtPlate;
    if (!GetPoseAt(DepthTime, PoseAtDepth) || !GetPoseAt(WantedTime(), PoseAtPlate))
    {
        ++Statistics.UncorrectedFrames;
        return;
    }

    const FTransform Motion = PoseAtDepth * PoseAtPlate.Inverse();
    const double Angle = FMath::RadiansToDegrees(Motion.GetRotation().GetNormalized().AngularDistance(FQuat::Identity));
    if (Angle > MaxMotion_deg || Motion.GetTranslation().Size() > MaxMotion_cm)
    {
        ++Statistics.UncorrectedFrames;
        return;
    }
    Statistics.MotionMax_deg = FMath::Max(Statistics.MotionMax_deg, Angle);
    DepthCameraMotion = Motion;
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

void UPlateSyncComponent::SmoothPose(float DeltaTime, FTransform& Pose)
{
    if (!bSmoothCG)
    {
        PoseFilter = nullptr;
        return;
    }
    if (!PoseFilter)
    {
        PoseFilter = NewObject<UAdaptiveSmoothingComponent>(GetTransientPackage());
        PoseFilter->CurrentModel = EAdaptiveModel::OneEuro;
    }
    // Set in every frame, so that both values can be tuned during play.
    for (FOneEuroAxisConfig& Axis : PoseFilter->OneEuroConfig)
    {
        Axis.FcMin = SmoothingMinCutoff_Hz;
        Axis.Beta = SmoothingBeta;
    }

    FVector Location;
    FRotator Rotation;
    const FVector RawLocation = Pose.GetLocation();
    const FRotator RawRotation = Pose.Rotator();
    PoseFilter->GetSmoothedTransform(DeltaTime, RawLocation, RawRotation, Location, Rotation);
    if (bLogSmoothing)
    {
        UE_LOG(LogPlateSync, Log, TEXT("TRACKDATA,%.4f,%s,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f"),
            GetWorld()->GetTimeSeconds(), *SmoothingLogLabel,
            RawLocation.X, RawLocation.Y, RawLocation.Z, RawRotation.Roll, RawRotation.Pitch, RawRotation.Yaw,
            Location.X, Location.Y, Location.Z, Rotation.Roll, Rotation.Pitch, Rotation.Yaw);
    }
    Pose.SetLocation(Location);
    Pose.SetRotation(Rotation.Quaternion());
}

void UPlateSyncComponent::UpdateSceneCaptures(float DeltaTime)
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
        || !GetPoseAt(WantedTime() + CGTrim_ms / 1000.0, PoseWanted))
    {
        ResetSceneCaptures();
        return;
    }
    bLastPoseValid = true;
    SmoothPose(DeltaTime, PoseWanted);

    // The anchor is the tracked pose placed in the level: Anchor = Pose * Stage.
    // Stage follows from the values of this frame, so the anchor of the wanted
    // moment is PoseWanted * Stage, independent of how the level is built. Pose
    // has to be the one that moved the anchor. If the anchor is smoothed, this is
    // the output of its smoothing component and not the tracked pose.
    if (const UAdaptiveSmoothingComponent* AnchorFilter = TrackerAnchor->FindComponentByClass<UAdaptiveSmoothingComponent>())
    {
        FTransform AnchorPose;
        if (AnchorFilter->GetLastOutput(AnchorPose))
        {
            PoseNow = AnchorPose;
        }
    }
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
    UpdateSceneCaptures(DeltaTime);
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

    int32 Received = 0;
    bool bMismatch = false;
    if (History.IsValid())
    {
        FScopeLock Lock(&History->Lock);
        Received = History->Received;
        History->Received = 0;
        bMismatch = History->bFormatMismatch;
    }
    const FStatistics Stats = Statistics;
    Statistics = FStatistics();
    const int32 Frames = FMath::Max(Stats.Frames, 1);

    if (bMismatch)
    {
        UE_LOG(LogPlateSync, Error, TEXT("LiveDepthTexture does not have the expected size (image size of the calibration) or format (8-bit BGRA, sRGB). The depth map is not updated."));
    }
    else if (History.IsValid() && Stats.Frames == 0)
    {
        UE_LOG(LogPlateSync, Warning, TEXT("No capture times from the depth receiver. Normal for the first line. Otherwise check that DepthReceiver is the receiver used by the level."));
    }

    // Depth offset: time between the plate image, as given by PlateDelay_ms, and
    // the depth frame shown with it. The real age of the plate is not measured.
    const FString Motion = !bCorrectCameraMotion ? FString(TEXT("camera movement not corrected"))
        : FString::Printf(TEXT("camera movement corrected up to %.2f deg, not possible in %d"), Stats.MotionMax_deg, Stats.UncorrectedFrames);
    UE_LOG(LogPlateSync, Log,
        TEXT("Plate delay %.0f ms | %d frames, %d depth frames received | newest depth is %.0f ms old (max %.0f), too late in %d | depth offset %.1f ms (max %.1f)%s, %s | tracking arrives after %.0f ms | CG %s, %d captures"),
        PlateDelay_ms, Stats.Frames, Received, Stats.AgeSum / Frames, Stats.AgeMax, Stats.LateFrames,
        Stats.ErrorSum / Frames, Stats.ErrorMax, bSyncDepth ? TEXT("") : TEXT(", newest frame shown"), *Motion,
        Clock->TrackingPacketAgeMs,
        !bSyncCG ? TEXT("newest") : bLastPoseValid ? TEXT("synced") : TEXT("NOT SYNCED (check TrackingSubject and TrackerAnchor)"),
        Captures.Num());
    if (const ILiveLinkClient* Client = GetLiveLinkClient())
    {
        UE_LOG(LogPlateSync, Log, TEXT("LiveLink offset %.1f ms removed from the pose time | CG trim %.0f ms | CG smoothing %s"),
            GetLiveLinkOffset(*Client, TrackingSubject) * 1000.0, CGTrim_ms,
            bSmoothCG ? *FString::Printf(TEXT("on (min cutoff %.2f Hz, beta %.2f)"), SmoothingMinCutoff_Hz, SmoothingBeta) : TEXT("off"));
    }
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
