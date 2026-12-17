#pragma once
#include "Subsystems/EngineSubsystem.h"
#include "ZEDLiveLinkSyncSubsystem.generated.h"

DECLARE_DYNAMIC_MULTICAST_DELEGATE(FZEDFrameArrived);

UCLASS()
class ZEDLIVELINK_API UZEDLiveLinkSyncSubsystem : public UEngineSubsystem
{
    GENERATED_BODY()
public:
    UPROPERTY(BlueprintAssignable, Category = "ZED LiveLink Events")
    FZEDFrameArrived OnZEDFrameArrived;

    /** True once the Jetson clock offset estimate is available. */
    UPROPERTY(BlueprintReadOnly, Category = "ZED LiveLink Clock Sync")
    bool bClockSynced = false;

    /** Jetson clock minus engine platform clock, in seconds. */
    UPROPERTY(BlueprintReadOnly, Category = "ZED LiveLink Clock Sync")
    double ClockOffsetSeconds = 0.0;

    /** Round trip of the clock sample behind the current estimate, in milliseconds. */
    UPROPERTY(BlueprintReadOnly, Category = "ZED LiveLink Clock Sync")
    float ClockRoundTripMs = 0.0f;

    /**
     * Time from ZED image capture on the Jetson to packet arrival on this
     * machine, in milliseconds, for the most recent tracking packet. Covers
     * capture, pose computation, local streaming on the Jetson and network
     * transfer.
     */
    UPROPERTY(BlueprintReadOnly, Category = "ZED LiveLink Clock Sync")
    float TrackingPacketAgeMs = 0.0f;
};