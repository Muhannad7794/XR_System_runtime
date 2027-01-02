#include "lighting_system/LightMatchingActor.h"

#include "lighting_system/BackgroundLightingRule.h"
#include "lighting_system/LightingReceiver.h"
#include "lighting_system/SkyCubemap.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/RectLightComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/SkyLightComponent.h"
#include "Components/SpotLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/TextureCube.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/PlatformTime.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "UObject/ConstructorHelpers.h"
#include "UObject/UObjectIterator.h"

namespace LightingSystem
{
    /** Seconds between two searches for new actors and scene captures. */
    constexpr double CheckInterval_s = 1.0;

    /** Thickness of the marker bars and length of the direction bar, in cm. */
    constexpr double MarkerBar = 1.5;
    constexpr double MarkerArrow = 30.0;

    /** Distance of the marker from the measured face, so that the depth of the
     *  real lamp does not hide it, in cm. */
    constexpr double MarkerOffset = 5.0;
}

ALightMatchingActor::ALightMatchingActor()
{
    PrimaryActorTick.bCanEverTick = true;
    PrimaryActorTick.bStartWithTickEnabled = true;

    RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));

    SkyLight = CreateDefaultSubobject<USkyLightComponent>(TEXT("MatchedSkyLight"));
    SkyLight->SetupAttachment(RootComponent);
    SkyLight->SetMobility(EComponentMobility::Movable);
    SkyLight->SourceType = SLS_SpecifiedCubemap;
    SkyLight->bRealTimeCapture = false;
    // The sky map also contains the light that comes from below.
    SkyLight->bLowerHemisphereIsBlack = false;
    // Without a cube map, the Sky Light would have no defined content.
    SkyLight->SetVisibility(false);

    BackgroundRule = CreateDefaultSubobject<UMatchedBackgroundRule>(TEXT("BackgroundRule"));
    StageLayers.Add(FName("AR_Objects"));

    static ConstructorHelpers::FObjectFinder<UStaticMesh> Mesh(TEXT("/Engine/BasicShapes/Cube.Cube"));
    static ConstructorHelpers::FObjectFinder<UMaterialInterface> Material(TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
    MarkerMesh = Mesh.Object;
    MarkerMaterial = Material.Object;
}

void ALightMatchingActor::Tick(float DeltaTime)
{
    Super::Tick(DeltaTime);

    if (!Receiver)
    {
        Receiver = NewObject<ULightingReceiver>(this, NAME_None, RF_Transient);
        Receiver->OnResult.BindUObject(this, &ALightMatchingActor::OnResult);
    }
    Receiver->Poll(NodeAddress, PollInterval_s);

    const double Now = FPlatformTime::Seconds();
    if (Now >= NextCheckTime)
    {
        NextCheckTime = Now + LightingSystem::CheckInterval_s;
        if (GetWorld()->IsGameWorld())
        {
            AssignStageChannel();
            if (bShowMarkers)
            {
                ShowMarkersInCaptures();
            }
        }
        UpdateStatus();
    }
}

#if WITH_EDITOR
void ALightMatchingActor::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
    Super::PostEditChangeProperty(Event);
    if (Result.Sequence != INDEX_NONE)
    {
        Apply();
    }
}
#endif

void ALightMatchingActor::Refresh()
{
    if (Receiver)
    {
        Receiver->Refresh();
    }
}

void ALightMatchingActor::OnResult(const FLightingResult& NewResult)
{
    Result = NewResult;
    Apply();
    const FLinearColor Correction = ChannelCorrection();
    UE_LOG(LogLightMatching, Log, TEXT("Brightness for %s: gain %.4f, channels %.4f %.4f %.4f, %d adjusted lamps."),
        IsWallProgram() ? TEXT("the LED wall") : TEXT("the composite"),
        Gain, Correction.R, Correction.G, Correction.B, LampAdjustments.Num());
    for (const FMeasuredLamp& Lamp : Result.Lamps)
    {
        UE_LOG(LogLightMatching, Log, TEXT("  lamp %d: %s, %s, at %s m, %.2f x %.2f m"),
            Lamp.Id,
            Lamp.bOn ? TEXT("on") : TEXT("off"),
            Lamp.Type == EMeasuredLampType::Area ? TEXT("area") : Lamp.Type == EMeasuredLampType::Spot ? TEXT("spot") : TEXT("directional"),
            *Lamp.Position.ToCompactString(), Lamp.Size.X, Lamp.Size.Y);
    }
}

// -----------------------------------------------------------------------------
// Lights
// -----------------------------------------------------------------------------

void ALightMatchingActor::Apply()
{
    const FTransform Stage = StageTransform();

    // Lamps that are no longer in the list.
    for (auto It = Lamps.CreateIterator(); It; ++It)
    {
        const int32 Id = It.Key();
        if (!Result.Lamps.ContainsByPredicate([Id](const FMeasuredLamp& Lamp) { return Lamp.Id == Id; }))
        {
            Remove(It.Value());
            It.RemoveCurrent();
        }
    }

    for (const FMeasuredLamp& Lamp : Result.Lamps)
    {
        FMatchedLamp& Matched = Lamps.FindOrAdd(Lamp.Id);
        ApplyStageLight(Lamp, Matched, Stage);
        ApplyMarker(Lamp, Matched, Stage);
    }
    ApplyBackground(Stage);
    ApplySky(Stage);
}

void ALightMatchingActor::ApplyStageLight(const FMeasuredLamp& Lamp, FMatchedLamp& Matched, const FTransform& Stage)
{
    if (!Lamp.bOn)
    {
        if (Matched.Stage)
        {
            Matched.Stage->SetVisibility(false);
        }
        return;
    }

    UClass* Class = Lamp.Type == EMeasuredLampType::Area ? URectLightComponent::StaticClass()
        : Lamp.Type == EMeasuredLampType::Spot ? USpotLightComponent::StaticClass()
        : UDirectionalLightComponent::StaticClass();
    if (Matched.Stage && Matched.Stage->GetClass() != Class)
    {
        Matched.Stage->DestroyComponent();
        Matched.Stage = nullptr;
    }
    if (!Matched.Stage)
    {
        Matched.Stage = CreateTransientComponent<ULightComponent>(Class, FString::Printf(TEXT("Lamp%d_Stage"), Lamp.Id));
    }

    ULightComponent* Light = Matched.Stage;
    Light->SetWorldLocationAndRotation(
        Stage.TransformPosition(Lamp.Position * LightingSystem::CentimetresPerMetre),
        Stage.TransformRotation(Lamp.Rotation.Quaternion()));

    const float Width = static_cast<float>(Lamp.Size.X * LightingSystem::CentimetresPerMetre);
    const float Height = static_cast<float>(Lamp.Size.Y * LightingSystem::CentimetresPerMetre);
    const float Range = LampRange_m * static_cast<float>(LightingSystem::CentimetresPerMetre);

    if (URectLightComponent* Rect = Cast<URectLightComponent>(Light))
    {
        Rect->SetIntensityUnits(ELightUnits::Candelas);
        Rect->SetAttenuationRadius(Range);
        Rect->SetSourceWidth(FMath::Max(Width, 1.0f));
        Rect->SetSourceHeight(FMath::Max(Height, 1.0f));
        // The measured face is the whole emitter, without barn doors in front.
        Rect->SetBarnDoorLength(0.0f);
        SetEmission(Rect, Lamp.Id, Lamp.Colour, Lamp.Intensity * UnitScale());
        Rect->SetLightingChannels(false, true, false);
    }
    else if (USpotLightComponent* Spot = Cast<USpotLightComponent>(Light))
    {
        // Unreal Engine uses half of the full beam angle.
        const float HalfAngle = 0.5f * (Lamp.BeamAngle > 0.0 ? static_cast<float>(Lamp.BeamAngle) : DefaultBeamAngle);
        Spot->SetIntensityUnits(ELightUnits::Candelas);
        Spot->SetAttenuationRadius(Range);
        Spot->SetOuterConeAngle(HalfAngle);
        Spot->SetInnerConeAngle(0.5f * HalfAngle);
        Spot->SetSourceRadius(0.5f * FMath::Max(Width, Height));
        SetEmission(Spot, Lamp.Id, Lamp.Colour, Lamp.Intensity * UnitScale());
        Spot->SetLightingChannels(false, true, false);
    }
    else if (UDirectionalLightComponent* Distant = Cast<UDirectionalLightComponent>(Light))
    {
        // The position is unknown, so the light is the same everywhere.
        SetEmission(Distant, Lamp.Id, Lamp.Colour, Lamp.IlluminanceAtProbe * UnitScale());
        Distant->SetLightingChannels(true, true, false);
    }
    Light->SetVisibility(true);
}

void ALightMatchingActor::ApplyBackground(const FTransform& Stage)
{
    const TArray<FBackgroundLight> Lights = BackgroundRule ? BackgroundRule->Evaluate(Result) : TArray<FBackgroundLight>();

    for (TPair<int32, FMatchedLamp>& Entry : Lamps)
    {
        UDirectionalLightComponent*& Component = Entry.Value.Background;
        const int32 LampId = Entry.Key;
        const int32 Index = Lights.IndexOfByPredicate([LampId](const FBackgroundLight& Light) { return Light.LampId == LampId; });
        if (Index == INDEX_NONE)
        {
            if (Component)
            {
                Component->SetVisibility(false);
            }
            continue;
        }

        if (!Component)
        {
            Component = CreateTransientComponent<UDirectionalLightComponent>(
                UDirectionalLightComponent::StaticClass(), FString::Printf(TEXT("Lamp%d_Background"), LampId));
        }
        const FBackgroundLight& Light = Lights[Index];
        Component->SetWorldRotation(Stage.TransformVectorNoScale(Light.Direction).Rotation());
        Component->SetLightSourceAngle(static_cast<float>(Light.SourceAngle));
        Component->SetCastShadows(Light.bCastShadows);
        // Fog, water and translucent materials support one distant light only.
        // The strongest lamp gets the highest priority.
        Component->ForwardShadingPriority = Lights.Num() - Index;
        SetEmission(Component, LampId, Light.Colour, Light.Illuminance * UnitScale());
        Component->SetLightingChannels(true, false, false);
        Component->SetVisibility(true);
        Component->MarkRenderStateDirty();
    }
}

void ALightMatchingActor::ApplySky(const FTransform& Stage)
{
    const FSkyCubemap Cubemap = BuildSkyCubemap(Result.Sky, Stage.GetRotation(), SkyFaceSize);
    if (!Cubemap.Texture)
    {
        SkyLight->SetVisibility(false);
        return;
    }
    SkyScale = Cubemap.Scale;
    SkyLuminance = Cubemap.MeanLuminance;
    SkyLight->SetVisibility(true);
    // The colour of a light is limited to 1, so the strongest channel moves into
    // the intensity.
    const FLinearColor Correction = ChannelCorrection();
    const float Strongest = FMath::Max3(Correction.R, Correction.G, Correction.B);
    SkyLight->SetLightColor(Strongest > 0.0f
        ? FLinearColor(Correction.R / Strongest, Correction.G / Strongest, Correction.B / Strongest)
        : FLinearColor::Black);
    SkyLight->SetIntensity(static_cast<float>(SkyScale * UnitScale() * Strongest));
    SkyLight->SetCubemap(Cubemap.Texture);
    SkyLight->RecaptureSky();
}

void ALightMatchingActor::SetEmission(ULightComponent* Light, int32 LampId, const FLinearColor& Colour, double Brightness) const
{
    FLinearColor Base = Colour;
    double Strength = Brightness;
    if (const FLampAdjustment* Adjustment = LampAdjustments.Find(LampId))
    {
        Strength *= Adjustment->Brightness;
        if (Adjustment->bReplaceColour)
        {
            Base = Adjustment->Colour;
        }
    }
    const double BaseLuminance = FMath::Max(static_cast<double>(LightingSystem::Luminance(Base)), 0.01);

    // The colour of a light is limited to 1, so the strongest channel moves into
    // the intensity.
    const FLinearColor Correction = ChannelCorrection();
    const FLinearColor Corrected(Base.R * Correction.R, Base.G * Correction.G, Base.B * Correction.B);
    const float Strongest = FMath::Max3(Corrected.R, Corrected.G, Corrected.B);

    Light->SetUseTemperature(false);
    Light->SetLightColor(Strongest > 0.0f
        ? FLinearColor(Corrected.R / Strongest, Corrected.G / Strongest, Corrected.B / Strongest)
        : FLinearColor::Black, true);
    Light->SetIntensity(static_cast<float>(Strength / BaseLuminance * Strongest));
}

bool ALightMatchingActor::IsWallProgram()
{
    // nDisplay starts the programs of its cluster with this argument.
    static const bool bWall = FParse::Param(FCommandLine::Get(), TEXT("dc_cluster"));
    return bWall;
}

FLinearColor ALightMatchingActor::ChannelCorrection() const
{
    FLinearColor Correction = ColourCorrection;
    if (IsWallProgram())
    {
        const float Wall = static_cast<float>(WallGain);
        Correction.R *= Wall * WallColourCorrection.R;
        Correction.G *= Wall * WallColourCorrection.G;
        Correction.B *= Wall * WallColourCorrection.B;
    }
    return FLinearColor(FMath::Max(Correction.R, 0.0f), FMath::Max(Correction.G, 0.0f), FMath::Max(Correction.B, 0.0f));
}

void ALightMatchingActor::ListLamps()
{
    Modify();
    for (const FMeasuredLamp& Lamp : Result.Lamps)
    {
        FLampAdjustment& Adjustment = LampAdjustments.FindOrAdd(Lamp.Id);
        if (!Adjustment.bReplaceColour && Lamp.bOn)
        {
            // Start value for a manual colour.
            Adjustment.Colour = Lamp.Colour;
        }
    }
}

double ALightMatchingActor::UnitScale() const
{
    // A white surface reflects illuminance / pi.
    return Gain * UE_DOUBLE_PI / FMath::Max(ReferenceIlluminance, 0.0001);
}

void ALightMatchingActor::UseCurrentLightAsReference()
{
    if (Result.Sequence == INDEX_NONE)
    {
        UE_LOG(LogLightMatching, Warning, TEXT("There is no result yet that could serve as a reference."));
        return;
    }
    double Illuminance = UE_DOUBLE_PI * SkyLuminance;
    for (const FMeasuredLamp& Lamp : Result.Lamps)
    {
        if (Lamp.bOn)
        {
            Illuminance += Lamp.Type == EMeasuredLampType::Directional ? Lamp.IlluminanceAtProbe : Lamp.IlluminanceAtTarget;
        }
    }
    if (Illuminance <= 0.0)
    {
        return;
    }
    Modify();
    ReferenceIlluminance = Illuminance;
    UE_LOG(LogLightMatching, Log, TEXT("ReferenceIlluminance is now %.1f."), ReferenceIlluminance);
    Apply();
}

FTransform ALightMatchingActor::StageTransform() const
{
    // The scale of the actor must not change measured distances.
    return StageOrigin ? FTransform(StageOrigin->GetActorQuat(), StageOrigin->GetActorLocation()) : FTransform::Identity;
}

// -----------------------------------------------------------------------------
// Components
// -----------------------------------------------------------------------------

template <typename T>
T* ALightMatchingActor::CreateTransientComponent(TSubclassOf<USceneComponent> Class, const FString& Name)
{
    const FName UniqueName = MakeUniqueObjectName(this, Class, FName(*Name));
    USceneComponent* Component = NewObject<USceneComponent>(this, Class, UniqueName, RF_Transient | RF_DuplicateTransient | RF_TextExportTransient);
    Component->SetMobility(EComponentMobility::Movable);
    Component->SetupAttachment(RootComponent);
    Component->RegisterComponent();
    return CastChecked<T>(Component);
}

void ALightMatchingActor::Remove(FMatchedLamp& Matched)
{
    if (Matched.Stage)
    {
        Matched.Stage->DestroyComponent();
    }
    if (Matched.Background)
    {
        Matched.Background->DestroyComponent();
    }
    if (Matched.Marker)
    {
        TArray<USceneComponent*> Parts;
        Matched.Marker->GetChildrenComponents(true, Parts);
        for (USceneComponent* Part : Parts)
        {
            Part->DestroyComponent();
        }
        Matched.Marker->DestroyComponent();
    }
    Matched = FMatchedLamp();
}

void ALightMatchingActor::AssignStageChannel() const
{
    for (TActorIterator<AActor> It(GetWorld()); It; ++It)
    {
        AActor* Actor = *It;
        if (!Actor->Layers.ContainsByPredicate([this](const FName& Layer) { return StageLayers.Contains(Layer); }))
        {
            continue;
        }
        TInlineComponentArray<UPrimitiveComponent*> Primitives(Actor);
        for (UPrimitiveComponent* Primitive : Primitives)
        {
            if (Primitive->LightingChannels.bChannel0 || !Primitive->LightingChannels.bChannel1)
            {
                Primitive->SetLightingChannels(false, true, false);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Check
// -----------------------------------------------------------------------------

void ALightMatchingActor::ApplyMarker(const FMeasuredLamp& Lamp, FMatchedLamp& Matched, const FTransform& Stage)
{
    // The size can change with every result, so the marker is built again.
    if (Matched.Marker)
    {
        FMatchedLamp Old;
        Old.Marker = Matched.Marker;
        Remove(Old);
        Matched.Marker = nullptr;
    }
    if (!bShowMarkers || !Lamp.bOn || Lamp.Type == EMeasuredLampType::Directional || !MarkerMesh)
    {
        return;
    }

    const FQuat Rotation = Stage.TransformRotation(Lamp.Rotation.Quaternion());
    const FVector Centre = Stage.TransformPosition(Lamp.Position * LightingSystem::CentimetresPerMetre);
    Matched.Marker = CreateTransientComponent<USceneComponent>(USceneComponent::StaticClass(), FString::Printf(TEXT("Lamp%d_Marker"), Lamp.Id));
    Matched.Marker->SetWorldLocationAndRotation(Centre + Rotation.GetForwardVector() * LightingSystem::MarkerOffset, Rotation);

    UMaterialInstanceDynamic* Material = MarkerMaterial ? UMaterialInstanceDynamic::Create(MarkerMaterial, this) : nullptr;
    if (Material)
    {
        Material->SetVectorParameterValue(FName("Color"), FLinearColor(0.0f, 1.0f, 0.0f));
    }

    // Four bars along the edges of the face and one along the light direction.
    const double Bar = LightingSystem::MarkerBar;
    const double Width = Lamp.Size.X * LightingSystem::CentimetresPerMetre;
    const double Height = Lamp.Size.Y * LightingSystem::CentimetresPerMetre;
    const struct
    {
        FVector Location;
        FVector Size;
    } Parts[] = {
        { FVector(0.0, 0.0, 0.5 * Height), FVector(Bar, Width + Bar, Bar) },
        { FVector(0.0, 0.0, -0.5 * Height), FVector(Bar, Width + Bar, Bar) },
        { FVector(0.0, 0.5 * Width, 0.0), FVector(Bar, Bar, Height + Bar) },
        { FVector(0.0, -0.5 * Width, 0.0), FVector(Bar, Bar, Height + Bar) },
        { FVector(0.5 * LightingSystem::MarkerArrow, 0.0, 0.0), FVector(LightingSystem::MarkerArrow, Bar, Bar) }
    };
    for (const auto& Part : Parts)
    {
        UStaticMeshComponent* Mesh = CreateTransientComponent<UStaticMeshComponent>(UStaticMeshComponent::StaticClass(), TEXT("MarkerBar"));
        Mesh->AttachToComponent(Matched.Marker, FAttachmentTransformRules::KeepRelativeTransform);
        Mesh->SetStaticMesh(MarkerMesh);
        // The basic cube has edges of 100 cm.
        Mesh->SetRelativeTransform(FTransform(FQuat::Identity, Part.Location, Part.Size / 100.0));
        if (Material)
        {
            Mesh->SetMaterial(0, Material);
        }
        Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        Mesh->SetCastShadow(false);
        Mesh->SetLightingChannels(true, true, false);
        Mesh->bVisibleInSceneCaptureOnly = GetWorld()->IsGameWorld();
        Mesh->MarkRenderStateDirty();
    }
}

void ALightMatchingActor::ShowMarkersInCaptures() const
{
    for (TObjectIterator<USceneCaptureComponent2D> It; It; ++It)
    {
        USceneCaptureComponent2D* Capture = *It;
        if (Capture->GetWorld() != GetWorld() || Capture->PrimitiveRenderMode != ESceneCapturePrimitiveRenderMode::PRM_UseShowOnlyList)
        {
            continue;
        }
        for (const TPair<int32, FMatchedLamp>& Entry : Lamps)
        {
            if (!Entry.Value.Marker)
            {
                continue;
            }
            for (USceneComponent* Part : Entry.Value.Marker->GetAttachChildren())
            {
                if (UPrimitiveComponent* Primitive = Cast<UPrimitiveComponent>(Part))
                {
                    Capture->ShowOnlyComponents.AddUnique(Primitive);
                }
            }
        }
    }
}

void ALightMatchingActor::UpdateStatus()
{
    FString Found;
    for (TActorIterator<AActor> It(GetWorld()); It; ++It)
    {
        if (*It == this)
        {
            continue;
        }
        TInlineComponentArray<ULightComponentBase*> Lights(*It);
        for (const ULightComponentBase* Light : Lights)
        {
            const bool bGlobal = Light->IsA<UDirectionalLightComponent>() || Light->IsA<USkyLightComponent>();
            if (bGlobal && Light->IsVisible() && Light->bAffectsWorld)
            {
                Found += (Found.IsEmpty() ? TEXT("") : TEXT(", ")) + It->GetActorNameOrLabel();
                break;
            }
        }
    }
    if (Found != Competitors)
    {
        Competitors = Found;
        if (!Competitors.IsEmpty())
        {
            UE_LOG(LogLightMatching, Warning, TEXT("These lights compete with the matched lighting: %s. Hide or delete them."), *Competitors);
        }
    }

    int32 Active = 0;
    for (const FMeasuredLamp& Lamp : Result.Lamps)
    {
        Active += Lamp.bOn ? 1 : 0;
    }
    Status = FString::Printf(TEXT("%s. Lamps on: %d."), Receiver ? *Receiver->GetStatus() : TEXT("Not started"), Active);
    if (!StageOrigin)
    {
        Status += TEXT(" StageOrigin is empty, the world origin is used.");
    }
    if (!Competitors.IsEmpty())
    {
        Status += TEXT(" Competing lights: ") + Competitors + TEXT(".");
    }
}
