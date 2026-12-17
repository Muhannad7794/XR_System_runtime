#pragma once

#include "CoreMinimal.h"
#include "HAL/Runnable.h"
#include "HAL/ThreadSafeBool.h"
#include "Interfaces/IPv4/IPv4Address.h"

#include <atomic>

DECLARE_LOG_CATEGORY_EXTERN(LogZEDClockSync, Log, All);

class FRunnableThread;
class FSocket;
class ISocketSubsystem;

/**
 * Estimates the offset between the Jetson system clock and the engine platform
 * clock (FPlatformTime::Seconds) over UDP.
 *
 * The estimator exchanges timestamped request/reply packets with
 * zed_clock_responder.py running on the Jetson. Each exchange yields four
 * timestamps:
 *   t0  engine clock, request sent
 *   t1  Jetson clock, request received
 *   t2  Jetson clock, reply sent
 *   t3  engine clock, reply received
 * from which
 *   offset     = ((t1 - t0) + (t2 - t3)) / 2   (Jetson clock minus engine clock)
 *   round trip = (t3 - t0) - (t2 - t1)
 *
 * Network delay is never perfectly symmetric, so the error of a single sample
 * is bounded by half its round trip. The estimator therefore keeps a sliding
 * window of samples, selects the one with the shortest round trip (the least
 * disturbed by queueing on the wireless link), and smooths that candidate over
 * time to follow the slow frequency drift between the two clocks.
 *
 * A Jetson capture timestamp converts to engine time as:
 *   EngineSeconds = JetsonSeconds - Offset
 *
 * All public methods are thread-safe.
 */
class ZEDLIVELINK_API FZEDClockSync : public FRunnable
{
public:
	/**
	 * @param InPort    UDP port of the responder on the Jetson.
	 * @param InRateHz  Request rate in exchanges per second.
	 */
	explicit FZEDClockSync(int32 InPort = 2001, float InRateHz = 10.0f);
	virtual ~FZEDClockSync();

	/** Creates the socket and starts the worker thread. */
	void Start();

	/** Stops the worker thread and waits for it to finish. */
	void Shutdown();

	/**
	 * Sets the responder address. A change of address discards the current
	 * estimate, since a different device has a different clock.
	 */
	void SetTarget(const FIPv4Address& InAddress);

	/**
	 * Returns the current estimate.
	 * @param OutOffsetSeconds     Jetson clock minus engine clock, in seconds.
	 * @param OutRoundTripSeconds  Round trip of the sample behind the estimate.
	 * @return false until enough samples have been collected.
	 */
	bool GetEstimate(double& OutOffsetSeconds, double& OutRoundTripSeconds) const;

	/**
	 * Converts a Jetson timestamp (nanoseconds since the Unix epoch, as
	 * delivered by the ZED SDK) into engine platform seconds.
	 * @return false if no valid estimate exists yet; OutEngineSeconds is then untouched.
	 */
	bool JetsonNanosecondsToEngineSeconds(uint64 JetsonNanoseconds, double& OutEngineSeconds) const;

	// Begin FRunnable interface
	virtual bool Init() override { return true; }
	virtual uint32 Run() override;
	virtual void Stop() override;
	virtual void Exit() override {}
	// End FRunnable interface

private:
	struct FSample
	{
		double OffsetSeconds = 0.0;
		double RoundTripSeconds = 0.0;
	};

	/** Adds one exchange to the window and updates the smoothed estimate. */
	void AddSample(double T0, double T1, double T2, double T3);

	/** Clears the window and the estimate. Caller holds EstimateLock. */
	void ResetEstimateLocked();

	/** Writes the periodic diagnostic line. Caller holds EstimateLock. */
	void LogStatusLocked(double Now);

	// Configuration
	const int32 Port;
	const double IntervalSeconds;

	// Networking
	FSocket* Socket = nullptr;
	ISocketSubsystem* SocketSubsystem = nullptr;
	FRunnableThread* Thread = nullptr;
	FThreadSafeBool bRunning = false;

	// Responder address in host byte order; 0 means not yet known.
	std::atomic<uint32> TargetIp{ 0 };
	uint32 ActiveTargetIp = 0;
	uint32 Sequence = 0;

	// Estimator state, guarded by EstimateLock
	mutable FCriticalSection EstimateLock;
	TArray<FSample> Window;
	int32 WindowNext = 0;
	int32 TotalSamples = 0;
	bool bHasEstimate = false;
	double SmoothedOffsetSeconds = 0.0;
	double BestRoundTripSeconds = 0.0;
	int32 ConsecutiveOutliers = 0;

	// Diagnostics, guarded by EstimateLock
	double LastStatusLogTime = 0.0;
	int32 SamplesSinceLog = 0;
	int32 TimeoutsSinceLog = 0;
	double RoundTripSumSinceLog = 0.0;

	// Tuning
	static constexpr int32 WindowSize = 30;               // 3 s of samples at 10 Hz
	static constexpr int32 MinSamplesForEstimate = 10;    // 1 s of samples at 10 Hz
	static constexpr double MaxAcceptedRoundTrip = 0.25;  // samples above this are discarded
	static constexpr double SmoothingAlpha = 0.2;         // weight of each new candidate
	static constexpr double OutlierThreshold = 0.05;      // 50 ms jump treated as an outlier
	static constexpr int32 OutliersBeforeReset = 10;      // persistent jump means the clock was stepped
	static constexpr double StatusLogInterval = 5.0;      // seconds between diagnostic lines
};