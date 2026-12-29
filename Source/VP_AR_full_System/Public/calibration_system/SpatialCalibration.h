#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "UObject/SoftObjectPath.h"
#include "SpatialCalibration.generated.h"

/**
 * USpatialCalibration
 *
 * The calibration of the camera rig: lens of the plate camera, lens of the depth
 * camera, and the position of the two cameras relative to each other. This asset
 * is the only place in the project that holds these values. They are read from
 * the "runtime" block of spatial_calibration.json, the result file of the
 * spatial alignment pipeline, and cannot be edited by hand.
 *
 * After a new calibration: replace the JSON file and press "Import From Json".
 *
 * Conventions
 *   Pixels at ImageWidth x ImageHeight, pixel centres at integer coordinates.
 *   Rotation and Translation use OpenCV axes (X right, Y down, Z forward), metres:
 *       point in plate camera = Rotation * point in depth camera + Translation
 *   LensOffset uses Unreal axes (X forward, Y right, Z up), centimetres.
 */
UCLASS(BlueprintType)
class VP_AR_FULL_SYSTEM_API USpatialCalibration : public UDataAsset
{
    GENERATED_BODY()

public:
    /** The result file. A relative path starts at the project folder. */
    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Import", meta = (FilePathFilter = "json", RelativeToGameDir))
    FFilePath JsonFile;

    /** Reads all values from JsonFile. If the file is missing or incomplete, the
     *  current values stay unchanged. ImportStatus shows the result. */
    UFUNCTION(CallInEditor, BlueprintCallable, Category = "Import")
    void ImportFromJson();

    /** Result of the last import. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Import")
    FString ImportStatus = TEXT("Nothing imported yet");

    /** Dataset, method and time of the calibration, as written in the file. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Import")
    FString Source;

    // ---- Image size ---------------------------------------------------------

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Image")
    int32 ImageWidth = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Image")
    int32 ImageHeight = 0;

    // ---- Plate camera -------------------------------------------------------

    /** Focal length in pixels (fx, fy). */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Plate Camera")
    FVector2D PlateFocal = FVector2D::ZeroVector;

    /** Principal point in pixels (cx, cy). */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Plate Camera")
    FVector2D PlateCentre = FVector2D::ZeroVector;

    /** Lens distortion, radial part (k1, k2, k3). */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Plate Camera")
    FVector PlateRadial = FVector::ZeroVector;

    /** Lens distortion, tangential part (p1, p2). */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Plate Camera")
    FVector2D PlateTangential = FVector2D::ZeroVector;

    // ---- Depth camera -------------------------------------------------------

    /** Focal length in pixels (fx, fy). */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth Camera")
    FVector2D DepthFocal = FVector2D::ZeroVector;

    /** Principal point in pixels (cx, cy). */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth Camera")
    FVector2D DepthCentre = FVector2D::ZeroVector;

    // ---- Depth camera to plate camera ---------------------------------------

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth To Plate")
    FVector RotationRow0 = FVector(1.0, 0.0, 0.0);

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth To Plate")
    FVector RotationRow1 = FVector(0.0, 1.0, 0.0);

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth To Plate")
    FVector RotationRow2 = FVector(0.0, 0.0, 1.0);

    /** In metres. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth To Plate")
    FVector Translation = FVector::ZeroVector;

    /** The same relation as position of the plate camera on the tracked depth
     *  camera, in centimetres. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth To Plate")
    FVector LensOffsetLocation = FVector::ZeroVector;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Depth To Plate")
    FRotator LensOffsetRotation = FRotator::ZeroRotator;

    // ---- Use ----------------------------------------------------------------

    /** False until an import has succeeded. */
    bool IsValidCalibration() const { return ImageWidth > 0 && ImageHeight > 0; }

    /** True if JsonFile exists and its content is not the imported one. */
    bool IsOutdated() const;

    /** Converts a plate pixel into its viewing direction (x/z, y/z). With
     *  bUndistort, the lens distortion is removed with the same method as in the
     *  material function MF_PlateLensCorrection. */
    FVector2D PixelToRay(double PixelX, double PixelY, bool bUndistort) const;

    USpatialCalibration();

#if WITH_EDITOR
    /** Selecting another file imports it. */
    virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
#endif

private:
    FString GetFullPath() const;

    /** Checksum of the imported file. */
    UPROPERTY()
    FString ImportedHash;
};
