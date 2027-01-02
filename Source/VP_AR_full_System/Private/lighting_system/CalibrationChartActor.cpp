#include "lighting_system/CalibrationChartActor.h"

#include "lighting_system/LightingTypes.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "UObject/ConstructorHelpers.h"

namespace CalibrationChart
{
    constexpr int32 Columns = 6;
    constexpr int32 Rows = 4;

    /** Share of its field that a patch fills. */
    constexpr double PatchShare = 0.85;

    /** Thickness of the board and of the patches in front of it, in cm. */
    constexpr double Thickness = 0.2;

    /** Published sRGB values of the ColorChecker Classic, from the upper left to
     *  the lower right patch. The last row runs from white to black. */
    static const FColor Values[Columns * Rows] = {
        FColor(115, 82, 68), FColor(194, 150, 130), FColor(98, 122, 157), FColor(87, 108, 67), FColor(133, 128, 177), FColor(103, 189, 170),
        FColor(214, 126, 44), FColor(80, 91, 166), FColor(193, 90, 99), FColor(94, 60, 108), FColor(157, 188, 64), FColor(224, 163, 46),
        FColor(56, 61, 150), FColor(70, 148, 73), FColor(175, 54, 60), FColor(231, 199, 31), FColor(187, 86, 149), FColor(8, 133, 161),
        FColor(243, 243, 242), FColor(200, 200, 200), FColor(160, 160, 160), FColor(122, 122, 121), FColor(85, 85, 85), FColor(52, 52, 52)
    };
}

ACalibrationChartActor::ACalibrationChartActor()
{
    RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));

    static ConstructorHelpers::FObjectFinder<UStaticMesh> Cube(TEXT("/Engine/BasicShapes/Cube.Cube"));
    static ConstructorHelpers::FObjectFinder<UMaterialInterface> Fallback(TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
    Material = Fallback.Object;

    auto AddSurface = [this](const FName& Name)
    {
        UStaticMeshComponent* Surface = CreateDefaultSubobject<UStaticMeshComponent>(Name);
        Surface->SetupAttachment(RootComponent);
        Surface->SetMobility(EComponentMobility::Movable);
        Surface->SetStaticMesh(Cube.Object);
        Surface->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        Surface->SetCastShadow(false);
        return Surface;
    };
    Board = AddSurface(FName(TEXT("Board")));
    for (int32 Index = 0; Index < CalibrationChart::Columns * CalibrationChart::Rows; ++Index)
    {
        Patches.Add(AddSurface(FName(*FString::Printf(TEXT("Patch%02d"), Index + 1))));
    }
}

void ACalibrationChartActor::OnConstruction(const FTransform& Transform)
{
    Super::OnConstruction(Transform);
    Build();
}

void ACalibrationChartActor::BeginPlay()
{
    Super::BeginPlay();
    Build();
    if (Material && Material->GetPathName().StartsWith(TEXT("/Engine/")))
    {
        UE_LOG(LogLightMatching, Warning, TEXT("%s uses the glossy default material. Assign a matte material before a calibration."), *GetName());
    }
}

void ACalibrationChartActor::Build()
{
    const bool bGreyCard = Chart == ECalibrationChart::GreyCard;
    SetSurface(Board, FVector::ZeroVector, FVector(CalibrationChart::Thickness, Size_cm.X, Size_cm.Y),
        bGreyCard ? FLinearColor(0.18f, 0.18f, 0.18f) : FLinearColor(0.03f, 0.03f, 0.03f));

    const double FieldWidth = Size_cm.X / CalibrationChart::Columns;
    const double FieldHeight = Size_cm.Y / CalibrationChart::Rows;
    for (int32 Index = 0; Index < Patches.Num(); ++Index)
    {
        UStaticMeshComponent* Patch = Patches[Index];
        if (!Patch)
        {
            continue;
        }
        Patch->SetVisibility(!bGreyCard);
        if (bGreyCard)
        {
            continue;
        }
        // Seen from the front, the positive Y axis points to the left.
        const int32 Column = Index % CalibrationChart::Columns;
        const int32 Row = Index / CalibrationChart::Columns;
        const FVector Location(
            CalibrationChart::Thickness,
            0.5 * Size_cm.X - (Column + 0.5) * FieldWidth,
            0.5 * Size_cm.Y - (Row + 0.5) * FieldHeight);
        const FVector Size(CalibrationChart::Thickness, CalibrationChart::PatchShare * FieldWidth, CalibrationChart::PatchShare * FieldHeight);
        SetSurface(Patch, Location, Size, FLinearColor::FromSRGBColor(CalibrationChart::Values[Index]));
    }
}

void ACalibrationChartActor::SetSurface(UStaticMeshComponent* Surface, const FVector& Location, const FVector& Size, const FLinearColor& Reflectance)
{
    if (!Surface)
    {
        return;
    }
    // The basic cube has edges of 100 cm.
    Surface->SetRelativeLocation(Location);
    Surface->SetRelativeScale3D(Size / 100.0);
    if (Material)
    {
        UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Material, this);
        Instance->SetVectorParameterValue(FName(TEXT("Color")), Reflectance);
        Surface->SetMaterial(0, Instance);
    }
}
