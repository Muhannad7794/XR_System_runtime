#include "ZEDLiveLinkSource.h"
#include "ZEDLiveLinkSyncSubsystem.h"

#include <string>

#include "ILiveLinkClient.h"
#include "LiveLinkTypes.h"
#include "LiveLinkFrameInterpolationProcessor.h"
#include "LiveLinkSubjectSettings.h"
#include "Roles/LiveLinkCameraRole.h"
#include "Roles/LiveLinkCameraTypes.h"
#include "Roles/LiveLinkAnimationRole.h"
#include "Roles/LiveLinkAnimationTypes.h"
#include "Roles/LiveLinkTransformRole.h"
#include "Roles/LiveLinkTransformTypes.h"

#include "Async/Async.h"
#include "Common/UdpSocketBuilder.h"
#include "HAL/RunnableThread.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include "Containers/UnrealString.h"
#include "Misc/Char.h"
#include "Containers/Array.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"

#define LOCTEXT_NAMESPACE "ZEDLiveLinkSource"

#define RECV_BUFFER_SIZE 0

// Selects the time label (WorldTime) attached to each LiveLink frame.
//   1: ZED capture time, converted from the Jetson clock into the engine
//      platform clock through FZEDClockSync. Frames are spaced as they were
//      captured, independent of network and processing jitter.
//   0: arrival time on the receiver thread (previous behaviour).
// Until the clock estimate is valid, or when a converted capture time fails
// the plausibility check, the arrival time is used for that frame.
static TAutoConsoleVariable<int32> CVarZEDUseCaptureTime(
	TEXT("ZED.LiveLink.UseCaptureTime"),
	1,
	TEXT("1: label LiveLink frames with the ZED capture time (requires clock sync). 0: label with the arrival time."),
	ECVF_Default);

// Plausibility window for a converted capture time, relative to its arrival.
// A capture time later than its arrival, or older than one second, indicates
// an invalid clock estimate rather than real transport delay.
static constexpr double MinPlausibleAgeSeconds = -0.005;
static constexpr double MaxPlausibleAgeSeconds = 1.0;

FZEDLiveLinkSource::FZEDLiveLinkSource(const FZEDLiveLinkSettings& InSettings)
	: Socket(nullptr)
	, bIsRunning(false)
	, Thread(nullptr)
	, WaitTime(FTimespan::FromMilliseconds(500))
{
	// defaults
	ZEDSettings = InSettings;

	SourceStatus = LOCTEXT("SourceStatus_NoConnection", "No Connection");
	SourceType = LOCTEXT("ZEDLiveLinkSourceType", "ZED LiveLink");
	SourceMachineName = FText::FromString(ZEDSettings.Endpoint.ToString());

	//setup socket
	if (ZEDSettings.Endpoint.Address.IsMulticastAddress())
	{
		Socket = FUdpSocketBuilder(TEXT("ZEDSOCKET"))
			.AsNonBlocking()
			.AsReusable()
			.BoundToPort(ZEDSettings.Endpoint.Port)
			.WithReceiveBufferSize(RECV_BUFFER_SIZE)

			.BoundToAddress(FIPv4Address::Any)
			.JoinedToGroup(ZEDSettings.Endpoint.Address)
			.WithMulticastLoopback()
			.WithMulticastTtl(2);

	}
	else
	{
		Socket = FUdpSocketBuilder(TEXT("ZEDSOCKET"))
			.AsNonBlocking()
			.AsReusable()
			.BoundToAddress(ZEDSettings.Endpoint.Address)
			.BoundToPort(ZEDSettings.Endpoint.Port)
			.WithReceiveBufferSize(RECV_BUFFER_SIZE);

		//UE_LOG(LogTemp, Warning, TEXT("Connect to %s : %d"), *ZEDSettings.Endpoint.Address.ToString(), ZEDSettings.Endpoint.Port);
	}

	RecvBuffer.SetNumUninitialized(RECV_BUFFER_SIZE);

	if ((Socket != nullptr) && (Socket->GetSocketType() == SOCKTYPE_Datagram))
	{
		SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);

		// The clock responder runs on the same device as the tracking sender,
		// on port 2001 next to the LiveLink port.
		ClockSync = MakeUnique<FZEDClockSync>(2001, 10.0f);

		Start();

		//SourceStatus = LOCTEXT("SourceStatus_Connecting", "Connecting");
	}
}

FZEDLiveLinkSource::~FZEDLiveLinkSource()
{
	Stop();
	if (ClockSync.IsValid())
	{
		ClockSync->Shutdown();
		ClockSync.Reset();
	}
	if (Thread != nullptr)
	{
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
	}
	if (Socket != nullptr)
	{
		Socket->Close();
		ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
	}
}

void FZEDLiveLinkSource::ReceiveClient(ILiveLinkClient* InClient, FGuid InSourceGuid)
{
	Client = InClient;
	SourceGuid = InSourceGuid;
}

bool FZEDLiveLinkSource::IsSourceStillValid() const
{
	// Source is valid if we have a valid thread and socket
	bool bIsSourceValid = bIsRunning && Thread != nullptr && Socket != nullptr;
	return bIsSourceValid;
}

bool FZEDLiveLinkSource::RequestSourceShutdown()
{
	Stop();

	SourceStatus = LOCTEXT("SourceStatus_Disconnected", "Disconnected");

	return true;
}
// FRunnable interface

void FZEDLiveLinkSource::Start()
{
	bIsRunning = true;

	ThreadName = "ZED UDP Receiver ";
	ThreadName.AppendInt(FAsyncThreadIndex::GetNext());

	Thread = FRunnableThread::Create(this, *ThreadName, 0, TPri_AboveNormal);

	if (ClockSync.IsValid())
	{
		ClockSync->Start();
	}
}

void FZEDLiveLinkSource::Stop()
{
	bIsRunning = false;
	if (ClockSync.IsValid())
	{
		ClockSync->Stop();
	}
}

uint32 FZEDLiveLinkSource::Run()
{
	TSharedRef<FInternetAddr> Sender = SocketSubsystem->CreateInternetAddr();
	while (bIsRunning)
	{
		if (Socket->Wait(ESocketWaitConditions::WaitForRead, WaitTime))
		{
			FirstConnection = false;
			SourceStatus = LOCTEXT("SourceStatus_Connected", "Connected");
			uint32 Size;
			while (Socket->HasPendingData(Size))
			{
				int32 Read = 0;
				RecvBuffer.SetNumUninitialized(FMath::Min(Size, 65507u)); // max size of UDP packet
				bool recv = Socket->RecvFrom(RecvBuffer.GetData(), RecvBuffer.Num(), Read, *Sender);
				// Arrival is stamped here on the receiver thread, before the hand-over
				// to the game thread adds its own delay.
				const double ArrivalSeconds = FPlatformTime::Seconds();
				if (recv)
				{
					if (Read > 0)
					{
						// The clock responder runs on the device that sends the tracking
						// packets, so its address is taken from the packet sender.
						if (ClockSync.IsValid())
						{
							FIPv4Address SenderAddress;
							if (FIPv4Address::Parse(Sender->ToString(false), SenderAddress) && SenderAddress.Value != LastSenderIp)
							{
								LastSenderIp = SenderAddress.Value;
								ClockSync->SetTarget(SenderAddress);
							}
						}

						TSharedPtr<TArray<uint8>, ESPMode::ThreadSafe> ReceivedData = MakeShareable(new TArray<uint8>());
						ReceivedData->SetNumUninitialized(Read);
						memcpy(ReceivedData->GetData(), RecvBuffer.GetData(), Read);
						AsyncTask(ENamedThreads::GameThread, [this, ReceivedData, ArrivalSeconds]() { ProcessReceivedData(ReceivedData, ArrivalSeconds); });
					}
				}
			}
		}
		else
		{
			if (!FirstConnection)
			{
				SourceStatus = LOCTEXT("SourceStatus_NoData", "No Data");
				ClearSubjects(); // clear subjects if no msg received for WaitTime (1sec).
			}
		}
	}
	return 0;
}

void FZEDLiveLinkSource::ProcessReceivedData(TSharedPtr<TArray<uint8>> ReceivedData, double ArrivalSeconds)
{
	/// CONVERTNG TO STRING
	FString recvedString;
	int32 Read = ReceivedData->Num();
	recvedString.Empty(ReceivedData->Num());
	for (uint8& Byte : *ReceivedData.Get())
	{
		recvedString += TCHAR(Byte);
	}

	FrameData frameData = FrameData(recvedString);
	FName SubjectName = FName(*frameData.Subject);

	FLiveLinkFrameDataStruct FrameData;

	FLiveLinkSubjectKey Key = FLiveLinkSubjectKey(SourceGuid, SubjectName);
	if (Client && bIsRunning)
	{
		if (frameData.bIsValid)
		{
			if (CurrentTimeStamp - frameData.Timestamp > 0) // clean all subjects when current ts > new ts. It happens if a SVO loops for example.
			{
				ClearSubjects();
			}
			else if (frameData.SubjectRole == ULiveLinkAnimationRole::StaticClass() && frameData.BodyTrackingState != EZEDTrackingState::Ok)
			{
				Client->RemoveSubject_AnyThread(Key);
				FScopeLock Lock(&SubjectsCriticalSection);
				{
					Subjects.Remove(SubjectName);
				}
			}
			else
			{
				FScopeLock Lock(&SubjectsCriticalSection);

				// Bypass the Engine's Virtual Subject check. 
				// Rely ONLY on the plugin's internal array to ensure Static Data is always sent on the first frame.
				if (!Subjects.Contains(SubjectName))
				{
					FLiveLinkSubjectPreset Preset;
					Preset.Key = Key;
					Preset.Role = frameData.SubjectRole;
					//Preset.bEnabled = true;

					if (Client->GetSources().Num() > 0)
					{
						Client->CreateSubject(Preset);
						Client->SetSubjectEnabled(Key, true);

						Subjects.Push(SubjectName);

						// Force Static Data to initialize the Subject and turn it Green
						if (frameData.SubjectRole == ULiveLinkCameraRole::StaticClass())
						{
							UpdateCameraStaticData(SubjectName, frameData.CameraTransform);

							// The editor rejects an interpolation processor while the
							// subject settings hold no role. Both are therefore set here.
							// Without interpolation LiveLink returns the closest pose,
							// which causes steps of one frame.
							if (ULiveLinkSubjectSettings* Settings = Cast<ULiveLinkSubjectSettings>(Client->GetSubjectSettings(Key)))
							{
								Settings->Role = ULiveLinkCameraRole::StaticClass();
								if (!Settings->InterpolationProcessor)
								{
									UClass* ProcessorClass = LoadClass<ULiveLinkFrameInterpolationProcessor>(
										nullptr, TEXT("/Script/LiveLink.LiveLinkBasicFrameInterpolationProcessor"));
									if (ProcessorClass)
									{
										Settings->InterpolationProcessor =
											NewObject<ULiveLinkFrameInterpolationProcessor>(Settings, ProcessorClass);
									}
								}
								UE_LOG(LogZEDClockSync, Log, TEXT("Camera subject '%s': interpolation %s"),
									*SubjectName.ToString(), Settings->InterpolationProcessor ? TEXT("on") : TEXT("off"));
							}
						}
						else if (frameData.SubjectRole == ULiveLinkAnimationRole::StaticClass())
						{
							UpdateAnimationStaticData(SubjectName, frameData.ParentsIdx, frameData.TargetBones);
						}
					}
				}

				// --- Frame time label.
				// The ZED image timestamp (Jetson clock, ns) is converted into the
				// engine platform clock with the current clock offset estimate. The
				// converted capture time becomes the frame's WorldTime, so LiveLink
				// interpolates between poses at the instants they were captured.
				// Arrival time is the fallback while no estimate exists or when the
				// converted value is implausible.
				double ClockOffset = 0.0;
				double ClockRoundTrip = 0.0;
				const bool bClockSynced = ClockSync.IsValid() && ClockSync->GetEstimate(ClockOffset, ClockRoundTrip);
				const double CaptureSeconds = bClockSynced
					? static_cast<double>(frameData.Timestamp) * 1e-9 - ClockOffset
					: ArrivalSeconds;
				const double AgeSeconds = ArrivalSeconds - CaptureSeconds;
				const bool bCapturePlausible = bClockSynced
					&& AgeSeconds >= MinPlausibleAgeSeconds
					&& AgeSeconds <= MaxPlausibleAgeSeconds;
				const bool bUseCaptureTime = bCapturePlausible && CVarZEDUseCaptureTime.GetValueOnGameThread() != 0;
				const double FrameWorldTime = bUseCaptureTime ? CaptureSeconds : ArrivalSeconds;

				if (frameData.SubjectRole == ULiveLinkCameraRole::StaticClass())
				{
					FrameData = FLiveLinkCameraFrameData::StaticStruct();
					FLiveLinkCameraFrameData& CameraData = *FrameData.Cast<FLiveLinkCameraFrameData>();

					CameraData.WorldTime = FrameWorldTime;
					CameraData.Transform = frameData.CameraTransform;

				}
				else if (frameData.SubjectRole == ULiveLinkAnimationRole::StaticClass())
				{
					FrameData = FLiveLinkAnimationFrameData::StaticStruct();
					FLiveLinkAnimationFrameData& AnimData = *FrameData.Cast<FLiveLinkAnimationFrameData>();

					AnimData.WorldTime = FrameWorldTime;
					AnimData.Transforms = frameData.BoneTransform;
				}

				Client->PushSubjectFrameData_AnyThread(Key, MoveTemp(FrameData));

				// --- Sync measurement hook: broadcast exactly once per genuine, valid,
				// newly processed packet from the Jetson, independent of whether the
				// pose itself changed. Consumed in Blueprint via the engine subsystem
				// to stamp real arrival time on the tracking side.
				if (GEngine)
				{
					if (UZEDLiveLinkSyncSubsystem* Sync = GEngine->GetEngineSubsystem<UZEDLiveLinkSyncSubsystem>())
					{
						// --- Clock sync diagnostics: capture-to-arrival age of this packet.
						if (bClockSynced)
						{
							const double AgeMs = AgeSeconds * 1000.0;

							Sync->bClockSynced = true;
							Sync->ClockOffsetSeconds = ClockOffset;
							Sync->ClockRoundTripMs = static_cast<float>(ClockRoundTrip * 1000.0);
							Sync->TrackingPacketAgeMs = static_cast<float>(AgeMs);

							// Periodic summary: min / mean / max age over the last interval,
							// the label source, and the engine clock check.
							if (AgeCount == 0)
							{
								AgeLogStartTime = ArrivalSeconds;
								AgeMinMs = AgeMs;
								AgeMaxMs = AgeMs;
								ArrivalLabelCount = 0;
								EngineClockDiffSumMs = 0.0;
							}
							AgeMinMs = FMath::Min(AgeMinMs, AgeMs);
							AgeMaxMs = FMath::Max(AgeMaxMs, AgeMs);
							AgeSumMs += AgeMs;
							++AgeCount;
							if (!bUseCaptureTime)
							{
								++ArrivalLabelCount;
							}
							// LiveLink evaluates subjects against the engine application
							// clock (FApp::GetCurrentTime), while frame labels use the
							// platform clock. The difference is expected to stay between
							// zero and minus one frame period (the application clock is
							// sampled at the start of the frame). A larger or growing value
							// means the custom timestep runs the application clock on a
							// different base, and the labels need the same base.
							EngineClockDiffSumMs += (FApp::GetCurrentTime() - FPlatformTime::Seconds()) * 1000.0;

							if (ArrivalSeconds - AgeLogStartTime >= 5.0)
							{
								UE_LOG(LogZEDClockSync, Log,
									TEXT("Tracking packet age: min %.1f ms | mean %.1f ms | max %.1f ms | packets %d | label %s (arrival-labelled %d) | app-platform clock %+.1f ms"),
									AgeMinMs, AgeSumMs / AgeCount, AgeMaxMs, AgeCount,
									CVarZEDUseCaptureTime.GetValueOnGameThread() != 0 ? TEXT("capture") : TEXT("arrival"),
									ArrivalLabelCount, EngineClockDiffSumMs / AgeCount);
								AgeSumMs = 0.0;
								AgeCount = 0;
							}
						}
						else
						{
							Sync->bClockSynced = false;
						}

						Sync->OnZEDFrameArrived.Broadcast();
					}
				}
			}
			CurrentTimeStamp = frameData.Timestamp;
		}
		else
		{
			SourceStatus = LOCTEXT("SourceStatus_DataError", "Data Error");

		}
	}
}

void FZEDLiveLinkSource::UpdateCameraStaticData(FName SubjectName, FTransform CameraPose)
{
	FLiveLinkSubjectKey Key = FLiveLinkSubjectKey(SourceGuid, SubjectName);
	FLiveLinkStaticDataStruct StaticData(FLiveLinkCameraStaticData::StaticStruct());
	FLiveLinkCameraStaticData& CameraData = *StaticData.Cast<FLiveLinkCameraStaticData>();

	CameraData.bIsAspectRatioSupported = false;
	CameraData.bIsFieldOfViewSupported = false;
	CameraData.bIsFocalLengthSupported = false;
	CameraData.bIsFocusDistanceSupported = false;
	CameraData.bIsProjectionModeSupported = false;

	Client->PushSubjectStaticData_AnyThread(Key, ULiveLinkCameraRole::StaticClass(), MoveTemp(StaticData));
}

void FZEDLiveLinkSource::UpdateAnimationStaticData(FName SubjectName, TArray<int>ParentsIdx, TArray<FName> TargetBones)
{
	FLiveLinkSubjectKey Key = FLiveLinkSubjectKey(SourceGuid, SubjectName);
	FLiveLinkStaticDataStruct StaticData(FLiveLinkSkeletonStaticData::StaticStruct());
	FLiveLinkSkeletonStaticData* SkeletonData = StaticData.Cast<FLiveLinkSkeletonStaticData>();
	SkeletonData->SetBoneNames(TargetBones);
	SkeletonData->SetBoneParents(ParentsIdx);
	Client->PushSubjectStaticData_AnyThread(Key, ULiveLinkAnimationRole::StaticClass(), MoveTemp(StaticData));
}

void FZEDLiveLinkSource::ClearSubjects()
{
	FScopeLock Lock(&SubjectsCriticalSection);
	{
		while (Subjects.Num() > 0)
		{
			auto Subject = Subjects.Pop();
			FLiveLinkSubjectKey KeyToRemove = FLiveLinkSubjectKey(SourceGuid, Subject);
			Client->RemoveSubject_AnyThread(KeyToRemove);
		}
	}
}

FString FZEDLiveLinkSource::GetConnectionString() const
{
	// This bridges the gap: It grabs Stereolabs' perfectly formatted string
	// and physically hands it to Unreal Engine's Preset Saver.
	return ZEDSettings.ToString();
}
#undef LOCTEXT_NAMESPACE