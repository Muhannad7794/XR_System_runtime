#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "DepthReprojectionActor.generated.h"

class UMaterialInstanceDynamic;
class UMaterialInterface;
class UMaterialParameterCollection;
class UPlateSyncComponent;
class USceneCaptureComponent2D;
class USpatialCalibration;
class UTextureRenderTarget2D;

/**
 * ADepthReprojectionActor
 *
 * Connects the calibration of the camera rig with the compositing:
 *
 *   Depth   Cleans the depth map, then draws it as seen by the plate camera, into
 *           RT_ZED_Reprojected. The compositing materials compare it with the
 *           depth of the CG layer.
 *   Lens    The plate shows the distortion of its real lens, CG has none. The
 *           lens values are written to a material parameter collection, which
 *           MF_PlateLensCorrection reads in all materials that combine plate and
 *           CG. The scene captures of the CG layer get a wider field of view, so
 *           that CG exists for every pixel of the plate.
 *   CG      The scene captures show all actors of the layers in CGLayers.
 *   Camera  The tracked camera gets the lens offset and the focal length of the
 *           plate camera.
 *   Sync    PlateSync selects the depth frame and the camera pose that belong to
 *           the current plate image.
 *
 * All calibrated values come from the asset in Calibration.
 */
UCLASS()
class VP_AR_FULL_SYSTEM_API ADepthReprojectionActor : public AActor
{
    GENERATED_BODY()

public:
    ADepthReprojectionActor();

    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
    virtual void Tick(float DeltaTime) override;

    /**
     * Selects the depth frame of the current plate image and draws the
     * reprojection. Call this from the Blueprint that runs the depth passes, at
     * the position of the reprojection pass. From the first call on, the actor
     * no longer draws in its own tick, so the pass runs once per frame.
     */
    UFUNCTION(BlueprintCallable, Category = "Depth Reprojection")
    void Reproject();

    // ---- Calibration --------------------------------------------------------

    /** All values of the two cameras (DA_SpatialCalibration). */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Calibration")
    USpatialCalibration* Calibration;

    /** Off: the plate is treated as free of distortion. Used to measure the
     *  effect of the correction. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Calibration")
    bool bCorrectLensDistortion = true;

    /** The camera that is attached to the tracked anchor. It receives the lens
     *  offset and the focal length at the start of play. Empty: no change. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Calibration")
    AActor* TrackedCamera;

    // ---- Depth --------------------------------------------------------------

    /** Synchronises depth and CG with the plate. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth")
    UPlateSyncComponent* PlateSync;

    /** M_ZED_DepthClean. Removes missing and false values at the outline of
     *  objects before the reprojection. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Depth")
    UMaterialInterface* DepthCleanMaterial;

    /** M_ZED_DepthReproject. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Depth")
    UMaterialInterface* ReprojectionMaterial;

    /** Result of the reprojection (RT_Z_Reprojected). */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Depth")
    UTextureRenderTarget2D* RT_ZED_Reprojected;

    /** Depth range of the stream in metres. Must be equal to the range set in the
     *  configuration of the depth streamer. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Depth")
    float DepthMin_Metres = 0.5f;

    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Depth")
    float DepthMax_Metres = 6.0f;

    // ---- CG layer -----------------------------------------------------------

    /** Actors in these layers are shown by the scene captures of the CG layer.
     *  Read at the start of play. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "CG Layer")
    TArray<FName> CGLayers;

    /** Colour target of the CG layer (RT_CG_Scene_color). */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "CG Layer")
    UTextureRenderTarget2D* RT_CG_Color;

    /** Depth target of the CG layer (RT_CG_SceneDepth). */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "CG Layer")
    UTextureRenderTarget2D* RT_CG_Depth;

    /** Parameter collection read by MF_PlateLensCorrection (MPC_PlateLens). */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "CG Layer")
    UMaterialParameterCollection* PlateLensParameters;

    /** Extra border of the CG image beyond the required field of view.
     *  0.004 leaves about 4 pixels at the left and right edge. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "CG Layer", meta = (ClampMin = "0", ClampMax = "0.2"))
    float OverscanMargin = 0.004f;

    /** Enlarges the CG targets so that the wider view keeps the sharpness of the
     *  plate. Off: the targets keep their size, CG is slightly softer. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "CG Layer")
    bool bResizeCGTargets = true;

private:
    void DrawReprojection();

    /** Writes the values that stay constant during play. */
    void WriteMaterialParameters();

    /** Writes the relation of the two cameras, including the camera movement
     *  between the depth frame and the plate image. */
    void WriteExtrinsics();

    /** Writes the lens values to the parameter collection. */
    void WriteLensParameters();

    /** Half the width and height of the CG image at distance 1, large enough to
     *  cover every plate pixel. */
    FVector2D ComputeCGExtent() const;

    /** Resolution of the CG targets, see bResizeCGTargets. */
    FIntPoint ComputeCGTargetSize() const;

    /** Finds the scene captures that draw into the CG targets and sets their
     *  field of view, target size and content. Returns false if none exist yet. */
    bool SetupSceneCaptures();

    void ShowCGLayers(const TArray<USceneCaptureComponent2D*>& Captures) const;
    void SetupTrackedCamera() const;

    /** Creates the clean-up pass and connects it to the reprojection. Returns
     *  false if an asset is missing. */
    bool SetupDepthPasses();

    UPROPERTY(Transient)
    UMaterialInstanceDynamic* DepthCleanMID;

    UPROPERTY(Transient)
    UMaterialInstanceDynamic* ReprojectionMID;

    /** Cleaned depth map, input of the reprojection. */
    UPROPERTY(Transient)
    UTextureRenderTarget2D* CleanDepth;

    bool bReady = false;
    bool bDrivenByBlueprint = false;
    bool bSceneCapturesReady = false;
    double SearchStartTime = 0.0;
    bool bSearchWarningShown = false;
    FIntPoint OriginalColorSize = FIntPoint::ZeroValue;
    FIntPoint OriginalDepthSize = FIntPoint::ZeroValue;
};
