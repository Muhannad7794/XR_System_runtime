#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "DepthReprojectionActor.generated.h"

class UMaterialParameterCollection;
class UPlateSyncComponent;
class USceneCaptureComponent2D;

/**
 * ADepthReprojectionActor
 *
 * Reprojects the ZED depth map from ZED camera space into Sony camera space
 * every frame using the calibrated stereo extrinsic matrix (R, T) and both
 * cameras' intrinsic matrices from the offline spatial calibration pipeline.
 *
 * The output render target RT_ZED_Reprojected contains the ZED depth values
 * correctly aligned to the Sony camera perspective. This render target is
 * consumed by the compositing material for per-pixel depth comparison against
 * the CG scene depth, enabling geometrically accurate AR occlusion.
 *
 * Synchronisation: PlateSync selects the depth frame, and the camera pose of the
 * CG layer, that belong to the current plate image.
 *
 * Lens: the plate shows the distortion of its real lens, CG has none. The lens
 * values are written once to a material parameter collection, which the material
 * function MF_PlateLensCorrection reads in all materials that combine plate and
 * CG. The scene captures of the CG layer get a wider field of view, so that CG
 * exists for every pixel of the plate.
 *
 * All calibrated parameters are exposed as instance-editable properties so
 * they can be updated when the physical rig configuration changes without
 * recompiling the project.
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

    // -------------------------------------------------------------------------
    // Render Targets
    // -------------------------------------------------------------------------

    /** Output render target in Sony camera space. This is what the compositing
     *  material samples for the real-world depth comparison.
     *  Assign RT_ZED_Reprojected here. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Targets")
    UTextureRenderTarget2D* RT_ZED_Reprojected;

    /** The reprojection material asset (M_ZED_DepthReproject).
     *  This material contains the HLSL Custom node that performs the warp. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Targets")
    UMaterialInterface* ReprojectionMaterial;

    // -------------------------------------------------------------------------
    // Sony Camera Intrinsics - from spatial_calibration.json, camera_matrix field
    // Values are in pixel units at the calibration resolution (1920x1080).
    // -------------------------------------------------------------------------

    /** Sony focal length in pixels along X axis (fx from Sony camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Sony Intrinsics")
    float Sony_FX;

    /** Sony focal length in pixels along Y axis (fy from Sony camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Sony Intrinsics")
    float Sony_FY;

    /** Sony principal point X in pixels (cx from Sony camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Sony Intrinsics")
    float Sony_CX;

    /** Sony principal point Y in pixels (cy from Sony camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Sony Intrinsics")
    float Sony_CY;

    // -------------------------------------------------------------------------
    // Synchronisation
    // -------------------------------------------------------------------------

    /** Aligns depth and CG with the moment the plate was filmed. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth Reprojection | Sync")
    UPlateSyncComponent* PlateSync;

    // -------------------------------------------------------------------------
    // Lens distortion of the plate camera, dist_coeffs in spatial_calibration.json
    // (order k1, k2, p1, p2, k3)
    // -------------------------------------------------------------------------

    /** Enable once the materials use MF_PlateLensCorrection. Off: lens values,
     *  field of view and target size of the CG layer are left as they are. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    bool bMaterialsUseLensFunction = false;

    /** Off: all distortion values are treated as zero. Used to measure the
     *  effect of the correction. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    bool bCorrectLensDistortion = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    float Plate_K1 = 0.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    float Plate_K2 = 0.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    float Plate_P1 = 0.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    float Plate_P2 = 0.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    float Plate_K3 = 0.0f;

    /** Parameter collection read by MF_PlateLensCorrection (MPC_PlateLens). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    UMaterialParameterCollection* PlateLensParameters;

    /** Colour target of the CG layer (RT_CG_Scene_color). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    UTextureRenderTarget2D* RT_CG_Color;

    /** Depth target of the CG layer (RT_CG_SceneDepth). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    UTextureRenderTarget2D* RT_CG_Depth;

    /** Extra border of the CG image beyond the required field of view.
     *  0.004 leaves about 4 pixels at the left and right edge. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens", meta = (ClampMin = "0", ClampMax = "0.2"))
    float OverscanMargin = 0.004f;

    /** Enlarges the CG targets so that the wider view keeps the sharpness of the
     *  plate. Off: the targets keep their size, CG is slightly softer. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Plate Lens")
    bool bResizeCGTargets = true;

    // -------------------------------------------------------------------------
    // ZED Camera Intrinsics - from spatial_calibration.json, camera_matrix field
    // Values are in pixel units at the calibration resolution (1920x1080).
    // -------------------------------------------------------------------------

    /** ZED focal length in pixels along X axis (fx from ZED camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | ZED Intrinsics")
    float ZED_FX;

    /** ZED focal length in pixels along Y axis (fy from ZED camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | ZED Intrinsics")
    float ZED_FY;

    /** ZED principal point X in pixels (cx from ZED camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | ZED Intrinsics")
    float ZED_CX;

    /** ZED principal point Y in pixels (cy from ZED camera_matrix). */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | ZED Intrinsics")
    float ZED_CY;

    // -------------------------------------------------------------------------
    // Extrinsic Parameters - from spatial_calibration.json, extrinsics field
    // These define the rigid transform from ZED camera space to Sony camera space.
    // R and T are from cv2.stereoCalibrate output.
    // -------------------------------------------------------------------------

    /** Extrinsic rotation expressed as Euler angles in degrees (XYZ order).
     *  Source: rotation_degrees field in spatial_calibration.json.
     *  Example: X=-0.33, Y=1.94, Z=0.35 */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Extrinsics")
    FVector ExtrinsicRotation_Degrees;

    /** Extrinsic translation in metres (converted from the cm values in the JSON).
     *  Source: translation_cm divided by 100.
     *  Example: X=-0.0771, Y=-0.1036, Z=-0.0411 */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Extrinsics")
    FVector ExtrinsicTranslation_Metres;

    // -------------------------------------------------------------------------
    // Depth Range - must match the constants in zed_streamer.py exactly
    // -------------------------------------------------------------------------

    /** Minimum depth in metres. Matches DEPTH_MIN_M in zed_streamer.py. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Range")
    float DepthMin_Metres;

    /** Maximum depth in metres. Matches DEPTH_MAX_M in zed_streamer.py. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Range")
    float DepthMax_Metres;

    /** Image width in pixels. Must match both cameras' capture resolution. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Range")
    float ImageWidth;

    /** Image height in pixels. Must match both cameras' capture resolution. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Depth Reprojection | Range")
    float ImageHeight;

private:
    /** Dynamic material instance created from ReprojectionMaterial at BeginPlay. */
    UPROPERTY()
    UMaterialInstanceDynamic* ReprojectionMID;

    /**
     * Computes the 3x3 rotation matrix from ExtrinsicRotation_Degrees using
     * XYZ Euler angle convention matching the output of the offline calibration
     * pipeline. Returns the matrix as three row vectors for HLSL consumption.
     */
    void ComputeRotationMatrix(FVector& OutRow0, FVector& OutRow1, FVector& OutRow2) const;

    /**
     * Pushes all calibrated parameters to the dynamic material instance.
     * Called at BeginPlay and whenever parameters change.
     */
    void UpdateMaterialParameters();

    /** Converts a plate pixel into the direction of its light ray (x/z, y/z),
     *  without lens distortion. Same method as MF_PlateLensCorrection. */
    FVector2D UndistortPixel(double PixelX, double PixelY) const;

    /** Half the width and height of the CG image at distance 1, large enough to
     *  cover every plate pixel. */
    FVector2D ComputeCGExtent() const;

    /** Writes the lens values to the parameter collection. */
    void UpdateLensParameters();

    /** Finds the scene captures that draw into the CG targets and sets their
     *  field of view and target size. Returns false if none exist yet. */
    bool SetupSceneCaptures();

    /** Resolution of the CG targets, see bResizeCGTargets. */
    FIntPoint ComputeCGTargetSize() const;

    void DrawReprojection();

    bool bDrivenByBlueprint = false;
    bool bSceneCapturesReady = false;
    double SearchStartTime = 0.0;
    bool bSearchWarningShown = false;
    FIntPoint OriginalColorSize = FIntPoint::ZeroValue;
    FIntPoint OriginalDepthSize = FIntPoint::ZeroValue;
};