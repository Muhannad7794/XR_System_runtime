#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "CalibrationChartActor.generated.h"

class UMaterialInterface;
class UStaticMesh;
class UStaticMeshComponent;

/** Kind of chart that the actor shows. */
UENUM()
enum class ECalibrationChart : uint8
{
    /** 24 patches in 4 rows of 6, with the published values of a ColorChecker
     *  Classic. */
    ColorChecker UMETA(DisplayName = "ColorChecker, 24 patches"),
    /** One matte surface that reflects 18 % of the light. */
    GreyCard UMETA(DisplayName = "Grey card, 18 %")
};

/**
 * ACalibrationChartActor
 *
 * Virtual copy of a calibration chart. It stands beside the real chart, in the
 * same light. The difference between both in the recorded image gives Gain and
 * ColourCorrection of ALightMatchingActor.
 *
 *   Composite   The actor belongs to the layer AR_Objects and stands beside the
 *               real chart on the stage.
 *   LED wall    The actor does not belong to AR_Objects and stands in the
 *               background, so that the wall shows it. The result is WallGain and
 *               WallColourCorrection.
 *
 * The chart faces along the X axis of the actor. Its origin is the centre.
 */
UCLASS()
class VP_AR_FULL_SYSTEM_API ACalibrationChartActor : public AActor
{
    GENERATED_BODY()

public:
    ACalibrationChartActor();

    virtual void OnConstruction(const FTransform& Transform) override;
    virtual void BeginPlay() override;

    UPROPERTY(EditAnywhere, Category = "Chart")
    ECalibrationChart Chart = ECalibrationChart::ColorChecker;

    /** Width and height of the real chart in centimetres. */
    UPROPERTY(EditAnywhere, Category = "Chart", meta = (ClampMin = "1"))
    FVector2D Size_cm = FVector2D(27.9, 21.6);

    /** Matte material: a vector parameter named Color connected to Base Color,
     *  Roughness 1, Specular 0. */
    UPROPERTY(EditAnywhere, Category = "Chart")
    UMaterialInterface* Material;

private:
    /** Places and colours all surfaces. */
    void Build();

    void SetSurface(UStaticMeshComponent* Surface, const FVector& Location, const FVector& Size, const FLinearColor& Reflectance);

    /** Dark frame behind the patches, or the surface of the grey card. */
    UPROPERTY(VisibleAnywhere, Category = "Chart", AdvancedDisplay)
    UStaticMeshComponent* Board;

    UPROPERTY()
    TArray<UStaticMeshComponent*> Patches;
};
