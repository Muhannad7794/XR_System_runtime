#include "ZEDClockSync.h"

#include "Common/UdpSocketBuilder.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/RunnableThread.h"
#include "IPAddress.h"
#include "Sockets.h"
#include "SocketSubsystem.h"

DEFINE_LOG_CATEGORY(LogZEDClockSync);

namespace ZEDClockSyncProtocol
{
	// Request: magic[4] | uint32 sequence | int64 t0 (engine clock, nanoseconds)
	// Reply:   magic[4] | uint32 sequence | int64 t0 echo | int64 t1_ns | int64 t2_ns
	// All fields little-endian, matching zed_clock_responder.py.
	static const uint8 RequestMagic[4] = { 'Z', 'C', 'S', '1' };
	static const uint8 ReplyMagic[4] = { 'Z', 'C', 'R', '1' };
	static constexpr int32 RequestSize = 16;
	static constexpr int32 ReplySize = 32;

	static_assert(PLATFORM_LITTLE_ENDIAN, "The clock sync protocol assumes a little-endian host.");
}

FZEDClockSync::FZEDClockSync(int32 InPort, float InRateHz)
	: Port(InPort)
	, IntervalSeconds(1.0 / FMath::Max(InRateHz, 1.0f))
{
	Window.Reserve(WindowSize);
}

FZEDClockSync::~FZEDClockSync()
{
	Shutdown();
}

void FZEDClockSync::Start()
{
	if (Thread != nullptr)
	{
		return;
	}

	SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	Socket = FUdpSocketBuilder(TEXT("ZEDClockSyncSocket"))
		.AsNonBlocking()
		.BoundToAddress(FIPv4Address::Any)
		.BoundToPort(0) // ephemeral local port; the responder replies to the sender address
		.Build();

	if (Socket == nullptr || SocketSubsystem == nullptr)
	{
		UE_LOG(LogZEDClockSync, Error, TEXT("Could not create the clock sync socket. Capture times stay unavailable."));
		return;
	}

	bRunning = true;
	Thread = FRunnableThread::Create(this, TEXT("ZED Clock Sync"), 0, TPri_AboveNormal);
}

void FZEDClockSync::Shutdown()
{
	bRunning = false;

	if (Thread != nullptr)
	{
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
	}

	if (Socket != nullptr)
	{
		Socket->Close();
		if (SocketSubsystem != nullptr)
		{
			SocketSubsystem->DestroySocket(Socket);
		}
		Socket = nullptr;
	}
}

void FZEDClockSync::Stop()
{
	bRunning = false;
}

void FZEDClockSync::SetTarget(const FIPv4Address& InAddress)
{
	TargetIp.store(InAddress.Value);
}

bool FZEDClockSync::GetEstimate(double& OutOffsetSeconds, double& OutRoundTripSeconds) const
{
	FScopeLock Lock(&EstimateLock);
	if (!bHasEstimate)
	{
		return false;
	}
	OutOffsetSeconds = SmoothedOffsetSeconds;
	OutRoundTripSeconds = BestRoundTripSeconds;
	return true;
}

bool FZEDClockSync::JetsonNanosecondsToEngineSeconds(uint64 JetsonNanoseconds, double& OutEngineSeconds) const
{
	double Offset = 0.0;
	double RoundTrip = 0.0;
	if (!GetEstimate(Offset, RoundTrip))
	{
		return false;
	}
	OutEngineSeconds = static_cast<double>(JetsonNanoseconds) * 1e-9 - Offset;
	return true;
}

uint32 FZEDClockSync::Run()
{
	using namespace ZEDClockSyncProtocol;

	TSharedRef<FInternetAddr> TargetAddr = SocketSubsystem->CreateInternetAddr();
	TSharedRef<FInternetAddr> FromAddr = SocketSubsystem->CreateInternetAddr();
	uint8 Request[RequestSize];
	uint8 Reply[64];

	while (bRunning)
	{
		const double CycleStart = FPlatformTime::Seconds();

		// Pick up a new or changed responder address.
		const uint32 CurrentTarget = TargetIp.load();
		if (CurrentTarget == 0)
		{
			FPlatformProcess::Sleep(static_cast<float>(IntervalSeconds));
			continue;
		}
		if (CurrentTarget != ActiveTargetIp)
		{
			ActiveTargetIp = CurrentTarget;
			TargetAddr->SetIp(ActiveTargetIp);
			TargetAddr->SetPort(Port);
			{
				FScopeLock Lock(&EstimateLock);
				ResetEstimateLocked();
			}
			UE_LOG(LogZEDClockSync, Log, TEXT("Clock sync target set to %s:%d"),
				*FIPv4Address(ActiveTargetIp).ToString(), Port);
		}

		// Send one request stamped with the engine clock.
		++Sequence;
		const double T0 = FPlatformTime::Seconds();
		const int64 T0Nanoseconds = static_cast<int64>(T0 * 1e9);
		FMemory::Memcpy(Request + 0, RequestMagic, 4);
		FMemory::Memcpy(Request + 4, &Sequence, 4);
		FMemory::Memcpy(Request + 8, &T0Nanoseconds, 8);

		int32 BytesSent = 0;
		Socket->SendTo(Request, RequestSize, BytesSent, *TargetAddr);

		// Wait for the matching reply until the end of this cycle.
		bool bGotReply = false;
		const double Deadline = CycleStart + IntervalSeconds;
		while (bRunning && !bGotReply)
		{
			const double Remaining = Deadline - FPlatformTime::Seconds();
			if (Remaining <= 0.0)
			{
				break;
			}
			if (!Socket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromSeconds(Remaining)))
			{
				break;
			}

			uint32 PendingSize = 0;
			while (Socket->HasPendingData(PendingSize))
			{
				int32 BytesRead = 0;
				if (!Socket->RecvFrom(Reply, sizeof(Reply), BytesRead, *FromAddr))
				{
					break;
				}
				const double T3 = FPlatformTime::Seconds();

				if (BytesRead != ReplySize || FMemory::Memcmp(Reply, ReplyMagic, 4) != 0)
				{
					continue;
				}

				uint32 ReplySequence = 0;
				int64 T1Nanoseconds = 0;
				int64 T2Nanoseconds = 0;
				FMemory::Memcpy(&ReplySequence, Reply + 4, 4);
				FMemory::Memcpy(&T1Nanoseconds, Reply + 16, 8);
				FMemory::Memcpy(&T2Nanoseconds, Reply + 24, 8);

				// Late replies to earlier requests are ignored: their t3 no
				// longer belongs to the t0 of the current request.
				if (ReplySequence != Sequence)
				{
					continue;
				}

				AddSample(T0, static_cast<double>(T1Nanoseconds) * 1e-9, static_cast<double>(T2Nanoseconds) * 1e-9, T3);
				bGotReply = true;
				break;
			}
		}

		{
			FScopeLock Lock(&EstimateLock);
			if (!bGotReply)
			{
				++TimeoutsSinceLog;
			}
			LogStatusLocked(FPlatformTime::Seconds());
		}

		// Hold the request rate.
		const double Elapsed = FPlatformTime::Seconds() - CycleStart;
		if (Elapsed < IntervalSeconds)
		{
			FPlatformProcess::Sleep(static_cast<float>(IntervalSeconds - Elapsed));
		}
	}

	return 0;
}

void FZEDClockSync::AddSample(double T0, double T1, double T2, double T3)
{
	const double RoundTrip = (T3 - T0) - (T2 - T1);
	const double Offset = ((T1 - T0) + (T2 - T3)) * 0.5;

	if (RoundTrip < 0.0 || RoundTrip > MaxAcceptedRoundTrip)
	{
		return;
	}

	FScopeLock Lock(&EstimateLock);

	// Sliding window of the most recent samples.
	FSample Sample;
	Sample.OffsetSeconds = Offset;
	Sample.RoundTripSeconds = RoundTrip;
	if (Window.Num() < WindowSize)
	{
		Window.Add(Sample);
	}
	else
	{
		Window[WindowNext] = Sample;
	}
	WindowNext = (WindowNext + 1) % WindowSize;
	++TotalSamples;
	++SamplesSinceLog;
	RoundTripSumSinceLog += RoundTrip;

	if (TotalSamples < MinSamplesForEstimate)
	{
		return;
	}

	// The sample with the shortest round trip carries the least asymmetric
	// delay and therefore the most trustworthy offset in the window.
	const FSample* Best = &Window[0];
	for (const FSample& Candidate : Window)
	{
		if (Candidate.RoundTripSeconds < Best->RoundTripSeconds)
		{
			Best = &Candidate;
		}
	}

	if (!bHasEstimate)
	{
		SmoothedOffsetSeconds = Best->OffsetSeconds;
		BestRoundTripSeconds = Best->RoundTripSeconds;
		bHasEstimate = true;
		UE_LOG(LogZEDClockSync, Log, TEXT("Clock sync established. Round trip %.2f ms."), BestRoundTripSeconds * 1000.0);
		return;
	}

	const double Deviation = Best->OffsetSeconds - SmoothedOffsetSeconds;
	if (FMath::Abs(Deviation) > OutlierThreshold)
	{
		// A single large jump is ignored. A persistent one means the Jetson
		// clock was stepped, so the estimate is rebuilt from the new value.
		if (++ConsecutiveOutliers >= OutliersBeforeReset)
		{
			UE_LOG(LogZEDClockSync, Warning, TEXT("Clock offset jumped by %.1f ms; estimate reset."), Deviation * 1000.0);
			SmoothedOffsetSeconds = Best->OffsetSeconds;
			ConsecutiveOutliers = 0;
		}
		return;
	}

	ConsecutiveOutliers = 0;
	SmoothedOffsetSeconds += SmoothingAlpha * Deviation;
	BestRoundTripSeconds = Best->RoundTripSeconds;
}

void FZEDClockSync::ResetEstimateLocked()
{
	Window.Reset();
	WindowNext = 0;
	TotalSamples = 0;
	bHasEstimate = false;
	SmoothedOffsetSeconds = 0.0;
	BestRoundTripSeconds = 0.0;
	ConsecutiveOutliers = 0;
}

void FZEDClockSync::LogStatusLocked(double Now)
{
	if (Now - LastStatusLogTime < StatusLogInterval)
	{
		return;
	}

	const double MeanRoundTripMs = SamplesSinceLog > 0 ? (RoundTripSumSinceLog / SamplesSinceLog) * 1000.0 : 0.0;

	if (bHasEstimate)
	{
		UE_LOG(LogZEDClockSync, Log,
			TEXT("Offset %.6f s | best RTT %.2f ms | mean RTT %.2f ms | samples %d | timeouts %d"),
			SmoothedOffsetSeconds, BestRoundTripSeconds * 1000.0, MeanRoundTripMs, SamplesSinceLog, TimeoutsSinceLog);
	}
	else if (ActiveTargetIp != 0)
	{
		UE_LOG(LogZEDClockSync, Warning,
			TEXT("No estimate yet | samples %d | timeouts %d. Check that zed_clock_responder.py runs on %s:%d."),
			SamplesSinceLog, TimeoutsSinceLog, *FIPv4Address(ActiveTargetIp).ToString(), Port);
	}

	LastStatusLogTime = Now;
	SamplesSinceLog = 0;
	TimeoutsSinceLog = 0;
	RoundTripSumSinceLog = 0.0;
}