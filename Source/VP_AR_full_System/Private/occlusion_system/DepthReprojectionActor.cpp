#include "occlusion_system/DepthReprojectionActor.h"

#include "calibration_system/SpatialCalibration.h"
#include "sync_system/PlateSyncComponent.h"

#include "CineCameraComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "UObject/UObjectIterator.h"

namespace
{
    /** Unreal axes (X forward, Y right, Z up) to OpenCV axes (X right, Y down,
     *  Z forward) and back. */
    FVector ToOpenCV(const FVector& V) { return FVector(V.Y, -V.Z, V.X); }
    FVector ToUnreal(const FVector& V) { return FVector(V.Z, V.X, -V.Y); }

    constexpr double CentimetresPerMetre = 100.0;
}

ADepthReprojectionActor::ADepthReprojectionActor()
{
    PrimaryActorTick.bCanEverTick = true;
    PrimaryActorTick.bStartWithTickEnabled = true;
    PlateSync = CreateDefaultSubobject<UPlateSyncComponent>(TEXT("PlateSync"));
    CGLayers.Add(FName("AR_Objects"));
}

void ADepthReprojectionActor::BeginPlay()
{
    Super::BeginPlay();

    if (!Calibration || !Calibration->IsValidCalibration())
    {
        UE_LOG(LogPlateSync, Error, TEXT("No calibration. Assign DA_SpatialCalibration to Calibration and press Import From Json in that asset. Depth and lens correction are off."));
        return;
    }
    if (!DepthCleanMaterial || !ReprojectionMaterial || !RT_ZED_Reprojected || !PlateLensParameters)
    {
        UE_LOG(LogPlateSync, Error, TEXT("Assign DepthCleanMaterial, ReprojectionMaterial, RT_ZED_Reprojected and PlateLensParameters. Depth and lens correction are off."));
        return;
    }
    if (Calibration->IsOutdated())
    {
        UE_LOG(LogPlateSync, Warning, TEXT("%s has changed since the import. Press Import From Json in %s to use the new values."), *Calibration->JsonFile.FilePath, *Calibration->GetName());
    }

    PlateSync->InitialiseDepth(FIntPoint(Calibration->ImageWidth, Calibration->ImageHeight));
    if (!SetupDepthPasses())
    {
        return;
    }

    WriteMaterialParameters();
    WriteLensParameters();
    SearchStartTime = GetWorld()->GetTimeSeconds();
    bReady = true;
    UE_LOG(LogPlateSync, Log, TEXT("Calibration in use: %s. Depth range %.2f to %.2f m."), *Calibration->Source, DepthMin_Metres, DepthMax_Metres);
}

void ADepthReprojectionActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    // Render targets are assets and keep changes after a play session.
    if (RT_CG_Color && OriginalColorSize.X > 0)
    {
        RT_CG_Color->ResizeTarget(OriginalColorSize.X, OriginalColorSize.Y);
    }
    if (RT_CG_Depth && OriginalDepthSize.X > 0)
    {
        RT_CG_Depth->ResizeTarget(OriginalDepthSize.X, OriginalDepthSize.Y);
    }
    Super::EndPlay(EndPlayReason);
}

void ADepthReprojectionActor::Tick(float DeltaTime)
{
    Super::Tick(DeltaTime);
    if (!bReady)
    {
        return;
    }

    // The scene captures can be created after this actor, so they are searched
    // until they exist.
    if (!bSceneCapturesReady)
    {
        bSceneCapturesReady = SetupSceneCaptures();
        if (bSceneCapturesReady)
        {
            SetupTrackedCamera();
        }
        else if (!bSearchWarningShown && GetWorld()->GetTimeSeconds() - SearchStartTime > 2.0)
        {
            bSearchWarningShown = true;
            UE_LOG(LogPlateSync, Error, TEXT("No scene capture draws into RT_CG_Color or RT_CG_Depth. Assign both render targets in the Details panel."));
        }
    }

    if (!bDrivenByBlueprint)
    {
        DrawReprojection();
    }
}

// -----------------------------------------------------------------------------
// Depth
// -----------------------------------------------------------------------------

void ADepthReprojectionActor::Reproject()
{
    bDrivenByBlueprint = true;
    DrawReprojection();
}

bool ADepthReprojectionActor::SetupDepthPasses()
{
    // Synchronised depth map -> clean-up -> reprojection.
    const struct
    {
        UMaterialInterface* Material;
        FName Parameter;
    } Inputs[] = {
        { DepthCleanMaterial, FName("DepthTex") },
        { ReprojectionMaterial, FName("ZEDDepthTex") }
    };
    for (const auto& Input : Inputs)
    {
        UTexture* DefaultTexture = nullptr;
        if (!Input.Material->GetTextureParameterValue(FHashedMaterialParameterInfo(Input.Parameter), DefaultTexture))
        {
            UE_LOG(LogPlateSync, Error, TEXT("%s has no texture parameter named %s. Depth is off."), *Input.Material->GetName(), *Input.Parameter.ToString());
            return false;
        }
    }

    // 32-bit float keeps the values between the 8-bit steps that the clean-up
    // calculates.
    CleanDepth = UKismetRenderingLibrary::CreateRenderTarget2D(this, Calibration->ImageWidth, Calibration->ImageHeight, RTF_R32f, FLinearColor::White, false);
    if (!CleanDepth)
    {
        UE_LOG(LogPlateSync, Error, TEXT("The render target for the cleaned depth map could not be created. Depth is off."));
        return false;
    }

    // Without a synchronised depth map, the clean-up keeps the default texture of
    // its material, the live depth stream.
    DepthCleanMID = UMaterialInstanceDynamic::Create(DepthCleanMaterial, this);
    if (UTextureRenderTarget2D* SyncedDepth = PlateSync->GetSyncedDepth())
    {
        DepthCleanMID->SetTextureParameterValue(FName("DepthTex"), SyncedDepth);
    }

    ReprojectionMID = UMaterialInstanceDynamic::Create(ReprojectionMaterial, this);
    ReprojectionMID->SetTextureParameterValue(FName("ZEDDepthTex"), CleanDepth);
    return true;
}

void ADepthReprojectionActor::DrawReprojection()
{
    if (!bReady)
    {
        return;
    }
    PlateSync->UpdateDepth();
    UKismetRenderingLibrary::DrawMaterialToRenderTarget(this, CleanDepth, DepthCleanMID);
    WriteExtrinsics();
    UKismetRenderingLibrary::DrawMaterialToRenderTarget(this, RT_ZED_Reprojected, ReprojectionMID);
}

void ADepthReprojectionActor::WriteMaterialParameters()
{
    const struct
    {
        const TCHAR* Name;
        double Value;
    } Values[] = {
        { TEXT("ZED_FX"), Calibration->DepthFocal.X },
        { TEXT("ZED_FY"), Calibration->DepthFocal.Y },
        { TEXT("ZED_CX"), Calibration->DepthCentre.X },
        { TEXT("ZED_CY"), Calibration->DepthCentre.Y },
        { TEXT("DepthMin_m"), DepthMin_Metres },
        { TEXT("DepthMax_m"), DepthMax_Metres },
        { TEXT("ImageWidth"), static_cast<double>(Calibration->ImageWidth) },
        { TEXT("ImageHeight"), static_cast<double>(Calibration->ImageHeight) }
    };
    for (const auto& Entry : Values)
    {
        ReprojectionMID->SetScalarParameterValue(FName(Entry.Name), static_cast<float>(Entry.Value));
    }
    WriteExtrinsics();
}

void ADepthReprojectionActor::WriteExtrinsics()
{
    // Calibration:  plate = R * depth(now) + T
    // Movement:     depth(now) = Rm * depth(capture) + Tm
    // Combined:     plate = (R * Rm) * depth(capture) + (R * Tm + T)
    // The columns of Rm are the images of the three OpenCV axes.
    const FTransform& Motion = PlateSync->GetDepthCameraMotion();
    const FVector ColumnX = ToOpenCV(Motion.TransformVectorNoScale(ToUnreal(FVector(1.0, 0.0, 0.0))));
    const FVector ColumnY = ToOpenCV(Motion.TransformVectorNoScale(ToUnreal(FVector(0.0, 1.0, 0.0))));
    const FVector ColumnZ = ToOpenCV(Motion.TransformVectorNoScale(ToUnreal(FVector(0.0, 0.0, 1.0))));
    const FVector Tm = ToOpenCV(Motion.GetTranslation()) / CentimetresPerMetre;

    const FVector Rows[] = { Calibration->RotationRow0, Calibration->RotationRow1, Calibration->RotationRow2 };
    const TCHAR* Names[] = { TEXT("R_Row0"), TEXT("R_Row1"), TEXT("R_Row2") };
    for (int32 i = 0; i < 3; ++i)
    {
        const FVector Row(
            FVector::DotProduct(Rows[i], ColumnX),
            FVector::DotProduct(Rows[i], ColumnY),
            FVector::DotProduct(Rows[i], ColumnZ));
        ReprojectionMID->SetVectorParameterValue(FName(Names[i]), FLinearColor(Row.X, Row.Y, Row.Z, 0.0f));
    }

    const FVector T = Calibration->Translation + FVector(
        FVector::DotProduct(Rows[0], Tm),
        FVector::DotProduct(Rows[1], Tm),
        FVector::DotProduct(Rows[2], Tm));
    ReprojectionMID->SetVectorParameterValue(FName("T_Metres"), FLinearColor(T.X, T.Y, T.Z, 0.0f));
}

// -----------------------------------------------------------------------------
// Lens
// -----------------------------------------------------------------------------

FVector2D ADepthReprojectionActor::ComputeCGExtent() const
{
    // The largest angles occur on the border of the plate.
    const double Width = Calibration->ImageWidth;
    const double Height = Calibration->ImageHeight;
    double MaxX = 0.0;
    double MaxY = 0.0;
    constexpr int32 Steps = 64;
    for (int32 i = 0; i <= Steps; ++i)
    {
        const double U = Width * i / Steps;
        const double V = Height * i / Steps;
        const FVector2D Border[] = {
            Calibration->PixelToRay(U, 0.0, bCorrectLensDistortion),
            Calibration->PixelToRay(U, Height, bCorrectLensDistortion),
            Calibration->PixelToRay(0.0, V, bCorrectLensDistortion),
            Calibration->PixelToRay(Width, V, bCorrectLensDistortion)
        };
        for (const FVector2D& Ray : Border)
        {
            MaxX = FMath::Max(MaxX, FMath::Abs(Ray.X));
            MaxY = FMath::Max(MaxY, FMath::Abs(Ray.Y));
        }
    }

    // The scene capture has square pixels and the shape of the plate.
    const double Aspect = Width / Height;
    const double HalfWidth = FMath::Max(MaxX, MaxY * Aspect) * (1.0 + OverscanMargin);
    return FVector2D(HalfWidth, HalfWidth / Aspect);
}

FIntPoint ADepthReprojectionActor::ComputeCGTargetSize() const
{
    if (!bResizeCGTargets)
    {
        const UTextureRenderTarget2D* Target = RT_CG_Depth ? RT_CG_Depth : RT_CG_Color;
        return Target ? FIntPoint(Target->SizeX, Target->SizeY) : FIntPoint(Calibration->ImageWidth, Calibration->ImageHeight);
    }
    // Same number of pixels per angle as the plate. Multiples of 16 keep the
    // 16:9 shape exact.
    const int32 Width = FMath::RoundToInt32(2.0 * ComputeCGExtent().X * Calibration->PlateFocal.X / 16.0) * 16;
    return FIntPoint(Width, FMath::RoundToInt32(static_cast<double>(Width) * Calibration->ImageHeight / Calibration->ImageWidth));
}

void ADepthReprojectionActor::WriteLensParameters()
{
    const FVector2D Extent = ComputeCGExtent();
    const FIntPoint TargetSize = ComputeCGTargetSize();
    const float Width = static_cast<float>(Calibration->ImageWidth);
    const float Height = static_cast<float>(Calibration->ImageHeight);
    const FVector Radial = bCorrectLensDistortion ? Calibration->PlateRadial : FVector::ZeroVector;
    const FVector2D Tangential = bCorrectLensDistortion ? Calibration->PlateTangential : FVector2D::ZeroVector;
    const struct
    {
        const TCHAR* Name;
        FLinearColor Value;
    } Values[] = {
        { TEXT("PlateIntrinsics"), FLinearColor(Calibration->PlateFocal.X, Calibration->PlateFocal.Y, Calibration->PlateCentre.X, Calibration->PlateCentre.Y) },
        { TEXT("PlateDistortion"), FLinearColor(Radial.X, Radial.Y, Tangential.X, Tangential.Y) },
        { TEXT("PlateDistortionK3AndExtent"), FLinearColor(Radial.Z, Extent.X, Extent.Y, 0.0f) },
        { TEXT("PlateSize"), FLinearColor(Width, Height, 1.0f / Width, 1.0f / Height) },
        { TEXT("CGTargetSize"), FLinearColor(TargetSize.X, TargetSize.Y, 1.0f / TargetSize.X, 1.0f / TargetSize.Y) }
    };
    for (const auto& Entry : Values)
    {
        const FName Name(Entry.Name);
        if (!PlateLensParameters->GetVectorParameterByName(Name))
        {
            UE_LOG(LogPlateSync, Error, TEXT("Vector parameter '%s' is missing in %s."), Entry.Name, *PlateLensParameters->GetName());
            continue;
        }
        UKismetMaterialLibrary::SetVectorParameterValue(this, PlateLensParameters, Name, Entry.Value);
    }
}

// -----------------------------------------------------------------------------
// CG layer and tracked camera
// -----------------------------------------------------------------------------

bool ADepthReprojectionActor::SetupSceneCaptures()
{
    TArray<USceneCaptureComponent2D*> Captures;
    for (TObjectIterator<USceneCaptureComponent2D> It; It; ++It)
    {
        if (It->GetWorld() == GetWorld() && It->TextureTarget
            && (It->TextureTarget == RT_CG_Color || It->TextureTarget == RT_CG_Depth))
        {
            Captures.Add(*It);
        }
    }
    if (Captures.Num() == 0)
    {
        return false;
    }

    PlateSync->SetSceneCaptures(Captures);
    ShowCGLayers(Captures);

    const float FieldOfView = static_cast<float>(FMath::RadiansToDegrees(2.0 * FMath::Atan(ComputeCGExtent().X)));
    for (USceneCaptureComponent2D* Capture : Captures)
    {
        Capture->FOVAngle = FieldOfView;
    }

    const FIntPoint Size = ComputeCGTargetSize();
    if (bResizeCGTargets)
    {
        auto Resize = [&Size](UTextureRenderTarget2D* Target, FIntPoint& Original)
        {
            if (Target)
            {
                Original = FIntPoint(Target->SizeX, Target->SizeY);
                Target->ResizeTarget(Size.X, Size.Y);
            }
        };
        Resize(RT_CG_Color, OriginalColorSize);
        Resize(RT_CG_Depth, OriginalDepthSize);
    }

    UE_LOG(LogPlateSync, Log, TEXT("%d CG scene captures, field of view %.2f degrees, target size %s, lens correction %s."),
        Captures.Num(), FieldOfView, bResizeCGTargets ? *Size.ToString() : TEXT("unchanged"), bCorrectLensDistortion ? TEXT("on") : TEXT("off"));
    return true;
}

void ADepthReprojectionActor::ShowCGLayers(const TArray<USceneCaptureComponent2D*>& Captures) const
{
    // Actors are added to the lists of the scene captures and never removed, so
    // Blueprints can add the actors that they spawn.
    FString Names;
    int32 Count = 0;
    for (TActorIterator<AActor> It(GetWorld()); It; ++It)
    {
        AActor* Actor = *It;
        if (!Actor->Layers.ContainsByPredicate([this](const FName& Layer) { return CGLayers.Contains(Layer); }))
        {
            continue;
        }
        for (USceneCaptureComponent2D* Capture : Captures)
        {
            Capture->PrimitiveRenderMode = ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList;
            Capture->ShowOnlyActors.AddUnique(Actor);
        }
        ++Count;
        Names += (Names.IsEmpty() ? TEXT("") : TEXT(", ")) + Actor->GetActorNameOrLabel();
    }
    if (Count == 0)
    {
        UE_LOG(LogPlateSync, Warning, TEXT("No actor is in the layers of CGLayers. The composite shows no CG."));
        return;
    }
    UE_LOG(LogPlateSync, Log, TEXT("CG layer shows %d actors: %s"), Count, *Names);
}

void ADepthReprojectionActor::SetupTrackedCamera() const
{
    if (!TrackedCamera)
    {
        return;
    }
    TrackedCamera->SetActorRelativeTransform(FTransform(Calibration->LensOffsetRotation, Calibration->LensOffsetLocation));

    if (UCineCameraComponent* Camera = TrackedCamera->FindComponentByClass<UCineCameraComponent>())
    {
        Camera->SetCurrentFocalLength(static_cast<float>(Calibration->PlateFocal.X * Camera->Filmback.SensorWidth / Calibration->ImageWidth));
    }
    UE_LOG(LogPlateSync, Log, TEXT("Lens offset %s cm set on the tracked camera."), *Calibration->LensOffsetLocation.ToCompactString());
}
