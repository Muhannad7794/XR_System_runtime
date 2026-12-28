#include "occlusion_system/DepthReprojectionActor.h"
#include "Kismet/KismetRenderingLibrary.h"
#include "Kismet/KismetMaterialLibrary.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Engine/World.h"
#include "Materials/MaterialParameterCollection.h"
#include "UObject/UObjectIterator.h"
#include "sync_system/PlateSyncComponent.h"

namespace
{
    // Iterations of the lens inversion. The remaining error after five is below
    // 0.001 pixels for the calibrated lens. MF_PlateLensCorrection uses the same.
    constexpr int32 LensIterations = 5;
}

ADepthReprojectionActor::ADepthReprojectionActor()
{
    PrimaryActorTick.bCanEverTick = true;
    PrimaryActorTick.bStartWithTickEnabled = true;

    PlateSync = CreateDefaultSubobject<UPlateSyncComponent>(TEXT("PlateSync"));

    // Default values matching zed_streamer.py constants
    DepthMin_Metres = 0.5f;
    DepthMax_Metres = 6.0f;
    ImageWidth = 1920.0f;
    ImageHeight = 1080.0f;

    // Default intrinsics - these must be overwritten in the Details panel
    // with values from spatial_calibration.json before use
    Sony_FX = 1000.0f;
    Sony_FY = 1000.0f;
    Sony_CX = 960.0f;
    Sony_CY = 540.0f;

    ZED_FX = 1000.0f;
    ZED_FY = 1000.0f;
    ZED_CX = 960.0f;
    ZED_CY = 540.0f;

    // Default extrinsics from the calibration example in the README
    // translation_cm: [-7.71, -10.36, -4.11] -> converted to metres
    ExtrinsicTranslation_Metres = FVector(-0.0771f, -0.1036f, -0.0411f);
    ExtrinsicRotation_Degrees = FVector(-0.33f, 1.94f, 0.35f);
}

void ADepthReprojectionActor::BeginPlay()
{
    Super::BeginPlay();

    if (!ReprojectionMaterial)
    {
        UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: ReprojectionMaterial is not assigned. Assign M_ZED_DepthReproject in the Details panel."));
        return;
    }

    if (!RT_ZED_Reprojected)
    {
        UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: RT_ZED_Reprojected is not assigned. Assign or create RT_ZED_Reprojected in the Details panel."));
        return;
    }

    // Create a dynamic material instance so scalar and vector parameters
    // can be set at runtime without affecting the base material asset.
    ReprojectionMID = UMaterialInstanceDynamic::Create(ReprojectionMaterial, this);

    if (!ReprojectionMID)
    {
        UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: Failed to create dynamic material instance."));
        return;
    }

    // Bind the depth map that belongs to the current plate image. Without it,
    // the material keeps its default texture, the live depth stream.
    PlateSync->InitialiseDepth(FIntPoint(FMath::RoundToInt32(ImageWidth), FMath::RoundToInt32(ImageHeight)));
    if (UTextureRenderTarget2D* SyncedDepth = PlateSync->GetSyncedDepth())
    {
        const FName ParameterName("ZEDDepthTex");
        UTexture* DefaultTexture = nullptr;
        if (ReprojectionMaterial->GetTextureParameterValue(FHashedMaterialParameterInfo(ParameterName), DefaultTexture))
        {
            ReprojectionMID->SetTextureParameterValue(ParameterName, SyncedDepth);
        }
        else
        {
            UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: %s has no texture parameter named ZEDDepthTex. The depth map is not synchronised."), *ReprojectionMaterial->GetName());
        }
    }

    // Push all calibrated parameters to the material
    UpdateMaterialParameters();
    UpdateLensParameters();
    SearchStartTime = GetWorld()->GetTimeSeconds();

    UE_LOG(LogTemp, Log, TEXT("ADepthReprojectionActor: Reprojection pipeline initialised. Depth range: %.2fm to %.2fm"), DepthMin_Metres, DepthMax_Metres);
}

void ADepthReprojectionActor::Tick(float DeltaTime)
{
    Super::Tick(DeltaTime);

    // The scene captures can be created after this actor, so they are searched
    // until they exist.
    if (!bSceneCapturesReady)
    {
        bSceneCapturesReady = SetupSceneCaptures();
        if (!bSceneCapturesReady && !bSearchWarningShown && GetWorld()->GetTimeSeconds() - SearchStartTime > 2.0)
        {
            bSearchWarningShown = true;
            UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: No scene capture draws into RT_CG_Color or RT_CG_Depth. Assign both render targets in the Details panel."));
        }
    }

    if (!bDrivenByBlueprint)
    {
        DrawReprojection();
    }
}

void ADepthReprojectionActor::Reproject()
{
    bDrivenByBlueprint = true;
    DrawReprojection();
}

void ADepthReprojectionActor::DrawReprojection()
{
    if (!ReprojectionMID || !RT_ZED_Reprojected)
    {
        return;
    }

    PlateSync->UpdateDepth();

    // Execute the reprojection shader every frame by drawing the material
    // as a full-screen quad into the reprojected render target.
    // This is a GPU-side operation - no CPU pixel iteration occurs.
    UKismetRenderingLibrary::DrawMaterialToRenderTarget(
        GetWorld(),
        RT_ZED_Reprojected,
        ReprojectionMID
    );
}

void ADepthReprojectionActor::ComputeRotationMatrix(
    FVector& OutRow0,
    FVector& OutRow1,
    FVector& OutRow2) const
{
    // Convert degrees to radians
    const float DegToRad = PI / 180.0f;
    const float Rx_rad = ExtrinsicRotation_Degrees.X * DegToRad;
    const float Ry_rad = ExtrinsicRotation_Degrees.Y * DegToRad;
    const float Rz_rad = ExtrinsicRotation_Degrees.Z * DegToRad;

    // Precompute trig values
    const float cx = FMath::Cos(Rx_rad);
    const float sx = FMath::Sin(Rx_rad);
    const float cy = FMath::Cos(Ry_rad);
    const float sy = FMath::Sin(Ry_rad);
    const float cz = FMath::Cos(Rz_rad);
    const float sz = FMath::Sin(Rz_rad);

    // Rotation matrix R = Rz * Ry * Rx (XYZ Euler convention matching OpenCV output)
    // This matrix rotates a point from ZED camera space to Sony camera space.
    // R * P_zed + T = P_sony
    //
    // Row 0: [cy*cz,  cz*sx*sy - cx*sz,  cx*cz*sy + sx*sz]
    // Row 1: [cy*sz,  cx*cz + sx*sy*sz,  cx*sy*sz - cz*sx]
    // Row 2: [-sy,    cy*sx,             cx*cy            ]

    OutRow0 = FVector(
        cy * cz,
        cz * sx * sy - cx * sz,
        cx * cz * sy + sx * sz
    );

    OutRow1 = FVector(
        cy * sz,
        cx * cz + sx * sy * sz,
        cx * sy * sz - cz * sx
    );

    OutRow2 = FVector(
        -sy,
        cy * sx,
        cx * cy
    );

    // The HLSL inverse transform uses R^T (transpose) to go from Sony back to ZED.
    // R^T rows are R columns - this is computed in the HLSL Custom node directly
    // from the row vectors passed here, so only the forward R rows are needed.
}

void ADepthReprojectionActor::UpdateMaterialParameters()
{
    if (!ReprojectionMID)
    {
        return;
    }

    // Compute the rotation matrix from calibrated Euler angles
    FVector Row0, Row1, Row2;
    ComputeRotationMatrix(Row0, Row1, Row2);

    // Pass rotation matrix rows to HLSL as vector parameters.
    // The HLSL uses these to build both R and R^T for the backward warp.
    ReprojectionMID->SetVectorParameterValue(FName("R_Row0"), FLinearColor(Row0.X, Row0.Y, Row0.Z, 0.0f));
    ReprojectionMID->SetVectorParameterValue(FName("R_Row1"), FLinearColor(Row1.X, Row1.Y, Row1.Z, 0.0f));
    ReprojectionMID->SetVectorParameterValue(FName("R_Row2"), FLinearColor(Row2.X, Row2.Y, Row2.Z, 0.0f));

    // Pass extrinsic translation in metres
    ReprojectionMID->SetVectorParameterValue(
        FName("T_Metres"),
        FLinearColor(
            ExtrinsicTranslation_Metres.X,
            ExtrinsicTranslation_Metres.Y,
            ExtrinsicTranslation_Metres.Z,
            0.0f
        )
    );

    // Sony intrinsics in pixel units
    ReprojectionMID->SetScalarParameterValue(FName("Sony_FX"), Sony_FX);
    ReprojectionMID->SetScalarParameterValue(FName("Sony_FY"), Sony_FY);
    ReprojectionMID->SetScalarParameterValue(FName("Sony_CX"), Sony_CX);
    ReprojectionMID->SetScalarParameterValue(FName("Sony_CY"), Sony_CY);

    // ZED intrinsics in pixel units
    ReprojectionMID->SetScalarParameterValue(FName("ZED_FX"), ZED_FX);
    ReprojectionMID->SetScalarParameterValue(FName("ZED_FY"), ZED_FY);
    ReprojectionMID->SetScalarParameterValue(FName("ZED_CX"), ZED_CX);
    ReprojectionMID->SetScalarParameterValue(FName("ZED_CY"), ZED_CY);

    // Depth range matching zed_streamer.py constants
    ReprojectionMID->SetScalarParameterValue(FName("DepthMin_m"), DepthMin_Metres);
    ReprojectionMID->SetScalarParameterValue(FName("DepthMax_m"), DepthMax_Metres);

    // Image dimensions
    ReprojectionMID->SetScalarParameterValue(FName("ImageWidth"), ImageWidth);
    ReprojectionMID->SetScalarParameterValue(FName("ImageHeight"), ImageHeight);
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

FVector2D ADepthReprojectionActor::UndistortPixel(double PixelX, double PixelY) const
{
    const double Xd = (PixelX - Sony_CX) / Sony_FX;
    const double Yd = (PixelY - Sony_CY) / Sony_FY;
    if (!bCorrectLensDistortion)
    {
        return FVector2D(Xd, Yd);
    }

    // The distortion model gives distorted from undistorted positions. Its
    // inverse has no formula, so the undistorted position is refined step by step.
    double X = Xd;
    double Y = Yd;
    for (int32 i = 0; i < LensIterations; ++i)
    {
        const double R2 = X * X + Y * Y;
        const double Radial = 1.0 + R2 * (Plate_K1 + R2 * (Plate_K2 + R2 * Plate_K3));
        const double Dx = 2.0 * Plate_P1 * X * Y + Plate_P2 * (R2 + 2.0 * X * X);
        const double Dy = Plate_P1 * (R2 + 2.0 * Y * Y) + 2.0 * Plate_P2 * X * Y;
        X = (Xd - Dx) / Radial;
        Y = (Yd - Dy) / Radial;
    }
    return FVector2D(X, Y);
}

FVector2D ADepthReprojectionActor::ComputeCGExtent() const
{
    // The largest angles occur on the border of the plate.
    double MaxX = 0.0;
    double MaxY = 0.0;
    constexpr int32 Steps = 64;
    for (int32 i = 0; i <= Steps; ++i)
    {
        const double U = ImageWidth * i / Steps;
        const double V = ImageHeight * i / Steps;
        const FVector2D Border[] = {
            UndistortPixel(U, 0.0), UndistortPixel(U, ImageHeight),
            UndistortPixel(0.0, V), UndistortPixel(ImageWidth, V)
        };
        for (const FVector2D& Ray : Border)
        {
            MaxX = FMath::Max(MaxX, FMath::Abs(Ray.X));
            MaxY = FMath::Max(MaxY, FMath::Abs(Ray.Y));
        }
    }

    // The scene capture has square pixels and the shape of the plate.
    const double Aspect = ImageWidth / ImageHeight;
    const double HalfWidth = FMath::Max(MaxX, MaxY * Aspect) * (1.0 + OverscanMargin);
    return FVector2D(HalfWidth, HalfWidth / Aspect);
}

void ADepthReprojectionActor::UpdateLensParameters()
{
    if (!bMaterialsUseLensFunction)
    {
        return;
    }
    if (!PlateLensParameters)
    {
        UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: PlateLensParameters is not assigned. Assign MPC_PlateLens in the Details panel."));
        return;
    }

    const FVector2D Extent = ComputeCGExtent();
    const FIntPoint TargetSize = ComputeCGTargetSize();
    const float On = bCorrectLensDistortion ? 1.0f : 0.0f;
    struct FNamedValue
    {
        FName Name;
        FLinearColor Value;
    };
    const FNamedValue Values[] = {
        { FName("PlateIntrinsics"), FLinearColor(Sony_FX, Sony_FY, Sony_CX, Sony_CY) },
        { FName("PlateDistortion"), FLinearColor(On * Plate_K1, On * Plate_K2, On * Plate_P1, On * Plate_P2) },
        { FName("PlateDistortionK3AndExtent"), FLinearColor(On * Plate_K3, static_cast<float>(Extent.X), static_cast<float>(Extent.Y), 0.0f) },
        { FName("PlateSize"), FLinearColor(ImageWidth, ImageHeight, 1.0f / ImageWidth, 1.0f / ImageHeight) },
        { FName("CGTargetSize"), FLinearColor(TargetSize.X, TargetSize.Y, 1.0f / TargetSize.X, 1.0f / TargetSize.Y) }
    };
    for (const FNamedValue& Entry : Values)
    {
        if (!PlateLensParameters->GetVectorParameterByName(Entry.Name))
        {
            UE_LOG(LogTemp, Error, TEXT("ADepthReprojectionActor: Vector parameter '%s' is missing in %s."), *Entry.Name.ToString(), *PlateLensParameters->GetName());
            continue;
        }
        UKismetMaterialLibrary::SetVectorParameterValue(this, PlateLensParameters, Entry.Name, Entry.Value);
    }
}

FIntPoint ADepthReprojectionActor::ComputeCGTargetSize() const
{
    if (!bResizeCGTargets)
    {
        const UTextureRenderTarget2D* Target = RT_CG_Depth ? RT_CG_Depth : RT_CG_Color;
        return Target ? FIntPoint(Target->SizeX, Target->SizeY)
            : FIntPoint(FMath::RoundToInt32(ImageWidth), FMath::RoundToInt32(ImageHeight));
    }
    // Same number of pixels per angle as the plate. Multiples of 16 keep the
    // 16:9 shape exact.
    const int32 Width = FMath::RoundToInt32(2.0 * ComputeCGExtent().X * Sony_FX / 16.0) * 16;
    return FIntPoint(Width, FMath::RoundToInt32(Width * ImageHeight / ImageWidth));
}

bool ADepthReprojectionActor::SetupSceneCaptures()
{
    if (!RT_CG_Color && !RT_CG_Depth)
    {
        return false;
    }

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
    if (!bMaterialsUseLensFunction)
    {
        UE_LOG(LogTemp, Log, TEXT("ADepthReprojectionActor: %d CG scene captures, lens correction not in use."), Captures.Num());
        return true;
    }

    const FVector2D Extent = ComputeCGExtent();
    const float FieldOfView = static_cast<float>(FMath::RadiansToDegrees(2.0 * FMath::Atan(Extent.X)));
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

    UE_LOG(LogTemp, Log, TEXT("ADepthReprojectionActor: %d CG scene captures, field of view %.2f degrees, target size %s, lens correction %s."),
        Captures.Num(), FieldOfView, bResizeCGTargets ? *Size.ToString() : TEXT("unchanged"), bCorrectLensDistortion ? TEXT("on") : TEXT("off"));
    return true;
}
