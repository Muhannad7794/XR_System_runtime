#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "LiveLinkTypes.h"
#include "PlateSyncComponent.generated.h"

class UAdaptiveSmoothingComponent;
class UNDIMediaReceiver;
class USceneCaptureComponent2D;
class UTexture;
class UTextureRenderTarget2D;
struct FDepthHistory;

DECLARE_LOG_CATEGORY_EXTERN(LogPlateSync, Log, All);

/**
 * UPlateSyncComponent
 *
 * Aligns the depth map and the CG layer with the moment the plate was filmed.
 *
 * The plate image reaches the composite with a constant delay. Depth frames and
 * camera poses arrive with a varying delay, but both carry the capture time of
 * the depth camera. That time is converted to engine time with the clock offset
 * measured by the ZEDLiveLink plugin. One value, PlateDelay_ms, therefore
 * defines the moment to show:
 *
 *   wanted moment = engine time of this frame - PlateDelay_ms
 *
 *   Depth   The last HistorySize depth frames are kept. The frame captured
 *           closest to the wanted moment is used. The depth camera is not locked
 *           to the plate camera, so up to half a frame of difference remains,
 *           more after a lost frame. The camera movement during this difference
 *           is known from the tracking and is handed to the reprojection, which
 *           then shows the depth map from the camera position of the wanted
 *           moment. The movement of people during this difference is not known
 *           and stays uncorrected.
 *   CG      The scene captures of the CG layer are placed at the camera pose of
 *           the wanted moment, interpolated between two tracked poses. The
 *           pose can be smoothed.
 *
 * Only the scene captures are moved. The tracked camera itself keeps the newest
 * pose, so an LED wall that is driven by it gets no additional delay.
 *
 * PlateDelay_ms must be at least as long as depth frames need to arrive. If the
 * plate is faster than that, the plate has to be delayed at its media source.
 * The log shows the measured arrival delay every few seconds.
 */
UCLASS(ClassGroup = (Compositing), meta = (BlueprintSpawnableComponent))
class VP_AR_FULL_SYSTEM_API UPlateSyncComponent : public UActorComponent
{
    GENERATED_BODY()

public:
    UPlateSyncComponent();

    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
    virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;

    // ---- Settings -----------------------------------------------------------

    /** Selects the depth frame by capture time. Off: the newest frame is used. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    bool bSyncDepth = true;

    /** Corrects the camera movement between the capture of the depth frame and
     *  the wanted moment. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    bool bCorrectCameraMotion = true;

    /** Places the CG scene captures at the pose of the wanted moment. Off: the
     *  scene captures follow the tracked camera directly. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    bool bSyncCG = true;

    /** Time from the exposure of a plate image to its use in the composite, in
     *  milliseconds. Includes the frame delay set at the media source. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync", meta = (ClampMin = "0", ClampMax = "400"))
    float PlateDelay_ms = 100.0f;

    /** Correction for the depth map only, in milliseconds. If the depth map is
     *  measured to be late by x ms while the CG layer is on time, enter x. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync", meta = (ClampMin = "-100", ClampMax = "100"))
    float DepthTrim_ms = 0.0f;

    /** Correction for the CG layer only, in milliseconds. If the CG layer is
     *  measured to be late by x ms, enter x. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync", meta = (ClampMin = "-100", ClampMax = "100"))
    float CGTrim_ms = 0.0f;

    /** Smooths the camera pose of the CG layer with the One Euro filter of the
     *  AdaptiveTracking plugin. Independent of the smoothing component of the
     *  tracked camera, which acts on the LED wall only. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync|Smoothing")
    bool bSmoothCG = false;

    /** Cutoff frequency of a still camera. Lower values remove more trembling. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync|Smoothing", meta = (ClampMin = "0.05", ClampMax = "15"))
    float SmoothingMinCutoff_Hz = 0.5f;

    /** Rise of the cutoff with the speed of the camera (degrees or centimetres per
     *  second). Higher values reduce the delay during movement. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync|Smoothing", meta = (ClampMin = "0", ClampMax = "50"))
    float SmoothingBeta = 5.0f;

    /** Writes the CG pose before and after the filter to the log in every frame,
     *  in the TRACKDATA format read by the validation of XR_System_Tracking. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync|Smoothing")
    bool bLogSmoothing = false;

    /** Name of the recording in the log. Has to differ from the label used by the
     *  tracked camera. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync|Smoothing")
    FString SmoothingLogLabel = TEXT("AR");

    /** The NDI receiver of the depth stream. Its timecode is the capture time. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    UNDIMediaReceiver* DepthReceiver = nullptr;

    /** The texture that shows the live depth stream (T_NDI_Depth). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    UTexture* LiveDepthTexture = nullptr;

    /** The LiveLink subject of the tracked depth camera. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    FLiveLinkSubjectName TrackingSubject;

    /** The actor that is moved by the tracking data. The CG scene captures are
     *  attached to it, directly or through other actors. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync")
    AActor* TrackerAnchor = nullptr;

    /** Number of depth frames kept. 10 frames cover 333 ms at 30 fps. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Plate Sync", meta = (ClampMin = "3", ClampMax = "20"))
    int32 HistorySize = 10;

    /** Seconds between two status lines in the log. 0 switches them off. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Plate Sync", meta = (ClampMin = "0"))
    float LogInterval_s = 5.0f;

    // ---- Used by the owning actor -------------------------------------------

    /** Prepares the depth history. Size: resolution of the depth stream. */
    void InitialiseDepth(FIntPoint Size);

    /** The depth map that belongs to the current plate image, filled by
     *  UpdateDepth(). It has the format and colour space of the live texture.
     *  Null if the settings are incomplete. */
    UTextureRenderTarget2D* GetSyncedDepth() const { return SyncedDepth; }

    /** Stores a newly arrived depth frame and selects the one to show. Must be
     *  called once per frame, before the synced depth map is read. */
    void UpdateDepth();

    /** Converts a point from the depth camera at the capture of the selected depth
     *  frame to the depth camera at the wanted moment. Unreal axes, centimetres.
     *  Identity if the movement is unknown or its correction is off. */
    const FTransform& GetDepthCameraMotion() const { return DepthCameraMotion; }

    /** Sets the scene captures that render the CG layer. */
    void SetSceneCaptures(const TArray<USceneCaptureComponent2D*>& InCaptures);

private:
    struct FCaptureEntry
    {
        TWeakObjectPtr<USceneCaptureComponent2D> Component;
        FTransform Relative;
    };

    /** Engine time of the wanted moment, in seconds. */
    double WantedTime() const;

    /** The tracked pose of the depth camera at a moment in engine time. */
    bool GetPoseAt(double Time, FTransform& OutPose) const;

    void UpdateDepthCameraMotion(double DepthTime);
    void UpdateSceneCaptures(float DeltaTime);
    void SmoothPose(float DeltaTime, FTransform& Pose);
    void ResetSceneCaptures();
    void LogStatus();

    UPROPERTY(Transient)
    UTextureRenderTarget2D* SyncedDepth = nullptr;

    /** Holds the state of the filter. Exists only while bSmoothCG is on. */
    UPROPERTY(Transient)
    UAdaptiveSmoothingComponent* PoseFilter = nullptr;

    /** Shared with the render thread. */
    TSharedPtr<FDepthHistory, ESPMode::ThreadSafe> History;

    FTransform DepthCameraMotion = FTransform::Identity;

    /** Collected for the status line of the log. */
    struct FStatistics
    {
        int32 Frames = 0;
        int32 LateFrames = 0;
        int32 UncorrectedFrames = 0;
        double AgeSum = 0.0;
        double AgeMax = 0.0;
        double ErrorSum = 0.0;
        double ErrorMax = 0.0;
        double MotionMax_deg = 0.0;
    };
    FStatistics Statistics;

    TArray<FCaptureEntry> Captures;
    bool bCapturesMoved = false;
    bool bLastPoseValid = false;
    double LastLogTime = 0.0;
};
