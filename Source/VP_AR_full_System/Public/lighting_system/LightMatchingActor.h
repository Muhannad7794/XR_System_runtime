#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "lighting_system/LightingTypes.h"
#include "LightMatchingActor.generated.h"

class UBackgroundLightingRule;
class UDirectionalLightComponent;
class ULightComponent;
class ULightingReceiver;
class UMaterialInterface;
class USceneComponent;
class USkyLightComponent;
class UStaticMesh;

/** Manual change of one lamp on top of its measured values. */
USTRUCT(BlueprintType)
struct FLampAdjustment
{
    GENERATED_BODY()

    /** Factor for the brightness. 1: as measured, 0.5: half as bright. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Lamp", meta = (ClampMin = "0"))
    double Brightness = 1.0;

    /** Use Colour in place of the measured colour. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Lamp")
    bool bReplaceColour = false;

    /** Changes the colour only. The brightness of the lamp stays the same. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Lamp", meta = (EditCondition = "bReplaceColour", HideAlphaChannel))
    FLinearColor Colour = FLinearColor::White;
};

/** The virtual lights of one physical lamp. */
USTRUCT()
struct FMatchedLamp
{
    GENERATED_BODY()

    /** Copy of the lamp at its real position. Lights the objects of the stage. */
    UPROPERTY(Transient)
    ULightComponent* Stage = nullptr;

    /** Distant light that represents the lamp in the background. */
    UPROPERTY(Transient)
    UDirectionalLightComponent* Background = nullptr;

    /** Outline of the measured face, for checking the position. */
    UPROPERTY(Transient)
    USceneComponent* Marker = nullptr;
};

/**
 * ALightMatchingActor
 *
 * Lights the virtual scene like the physical studio, with the results of the
 * lighting node (XR_System_Lighting):
 *
 *   Stage        Each lamp becomes a Rect Light or Spot Light with the measured
 *                position, tilt, size, colour and intensity. It lights the actors
 *                of the layers in StageLayers (the AR objects), which stand in the
 *                same space as the lamps.
 *   Background   BackgroundRule turns the lamps into distant lights for all other
 *                actors, because the light of a lamp fades within a few metres.
 *   Ambient      The remaining light of the studio becomes the cube map of one Sky
 *                Light, which lights the whole scene.
 *
 * Stage and background are separated with lighting channels: channel 1 is the
 * stage, channel 0 (the default of every actor and light) is the background.
 *
 * Only lights created by this actor are changed. Lights placed by hand stay
 * untouched and light the background, or the stage if channel 1 is enabled on
 * them. Other Directional Lights and Sky Lights compete with the matched lighting
 * and are reported in Status.
 *
 * Brightness and colour are corrected in three steps:
 *
 *   Gain, ColourCorrection            From the comparison of a real and a virtual
 *                                     chart in the composite. For all lights.
 *   WallGain, WallColourCorrection    The same comparison on the LED wall, whose
 *                                     screens have their own brightness and colour.
 *                                     Used only by the nDisplay program that draws
 *                                     the wall.
 *   LampAdjustments                   Optional manual change of single lamps.
 *
 * The program of the LED wall reads these values from the saved level. After a
 * change, the level has to be saved and the wall started again.
 *
 * The actor works in the editor and during play. In the editor, the AR objects
 * show the light of the background, because their channel is only changed during
 * play.
 */
UCLASS()
class VP_AR_FULL_SYSTEM_API ALightMatchingActor : public AActor
{
    GENERATED_BODY()

public:
    ALightMatchingActor();

    virtual void Tick(float DeltaTime) override;
    virtual bool ShouldTickIfViewportsOnly() const override { return true; }
#if WITH_EDITOR
    virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
#endif

    // ---- Source -------------------------------------------------------------

    /** Address of the lighting node. */
    UPROPERTY(EditAnywhere, Category = "Source")
    FString NodeAddress = TEXT("http://192.168.50.66:8080");

    /** Seconds between two requests for a new result. */
    UPROPERTY(EditAnywhere, Category = "Source", meta = (ClampMin = "0.2", ClampMax = "60"))
    float PollInterval_s = 1.0f;

    /** The actor at the origin of the camera tracking (StageRoot). Empty: the
     *  origin of the world. */
    UPROPERTY(EditAnywhere, Category = "Source")
    AActor* StageOrigin;

    /** Connection, lamps in use and problems. */
    UPROPERTY(VisibleAnywhere, Transient, Category = "Source")
    FString Status;

    /** Downloads the last result again. */
    UFUNCTION(CallInEditor, BlueprintCallable, Category = "Source")
    void Refresh();

    // ---- Brightness ---------------------------------------------------------

    /** Measured illuminance that lights a white surface to a scene brightness of
     *  1. It converts the relative values of the lighting node to the scene and
     *  has to stay constant, otherwise a dimmed lamp would not look dimmer. */
    UPROPERTY(EditAnywhere, Category = "Brightness", meta = (ClampMin = "0.0001"))
    double ReferenceIlluminance = 137000.0;

    /** Correction from the comparison of a real and a virtual grey card. */
    UPROPERTY(EditAnywhere, Category = "Brightness", meta = (ClampMin = "0"))
    double Gain = 1.0;

    /** Correction for red, green and blue from the same comparison, in linear
     *  values. 1, 1, 1: no change. Values above 1 are allowed. */
    UPROPERTY(EditAnywhere, Category = "Brightness", meta = (HideAlphaChannel))
    FLinearColor ColourCorrection = FLinearColor::White;

    /** Additional factor for the LED wall. */
    UPROPERTY(EditAnywhere, Category = "Brightness|LED Wall", meta = (ClampMin = "0"))
    double WallGain = 1.0;

    /** Additional correction for red, green and blue on the LED wall, in linear
     *  values. 1, 1, 1: no change. */
    UPROPERTY(EditAnywhere, Category = "Brightness|LED Wall", meta = (HideAlphaChannel))
    FLinearColor WallColourCorrection = FLinearColor::White;

    /** Manual changes of single lamps by their id. Lamps that are not in the list
     *  are used as measured. */
    UPROPERTY(EditAnywhere, Category = "Brightness|Lamps")
    TMap<int32, FLampAdjustment> LampAdjustments;

    /** Adds all lamps of the current result to LampAdjustments. */
    UFUNCTION(CallInEditor, BlueprintCallable, Category = "Brightness|Lamps")
    void ListLamps();

    /** Sets ReferenceIlluminance to the light that arrives at the reference point
     *  now. A start value until the grey card has been measured. */
    UFUNCTION(CallInEditor, BlueprintCallable, Category = "Brightness")
    void UseCurrentLightAsReference();

    // ---- Stage --------------------------------------------------------------

    /** Actors in these layers are lit by the copies of the lamps. */
    UPROPERTY(EditAnywhere, Category = "Stage")
    TArray<FName> StageLayers;

    /** Beam angle of spot lamps for which none was measured, in degrees. */
    UPROPERTY(EditAnywhere, Category = "Stage", meta = (ClampMin = "5", ClampMax = "160"))
    float DefaultBeamAngle = 60.0f;

    /** Distance at which the light of a lamp ends, in metres. */
    UPROPERTY(EditAnywhere, Category = "Stage", meta = (ClampMin = "1"))
    float LampRange_m = 20.0f;

    // ---- Background ---------------------------------------------------------

    /** Decides how the lamps light the background. */
    UPROPERTY(EditAnywhere, Instanced, Category = "Background")
    UBackgroundLightingRule* BackgroundRule;

    /** Ambient light of the studio for the whole scene. */
    UPROPERTY(VisibleAnywhere, Category = "Background")
    USkyLightComponent* SkyLight;

    /** Width of one side of the sky cube map in pixels. */
    UPROPERTY(EditAnywhere, Category = "Background", AdvancedDisplay, meta = (ClampMin = "16", ClampMax = "1024"))
    int32 SkyFaceSize = 256;

    // ---- Check --------------------------------------------------------------

    /** Shows the outline and the direction of every lamp. In the composite, the
     *  outline has to lie on the real lamp. During play, the outlines are visible
     *  in the scene captures only, not on the LED wall. */
    UPROPERTY(EditAnywhere, Category = "Check")
    bool bShowMarkers = false;

private:
    void OnResult(const FLightingResult& NewResult);

    /** Creates, updates and removes all lights according to the last result. */
    void Apply();

    void ApplyStageLight(const FMeasuredLamp& Lamp, FMatchedLamp& Matched, const FTransform& Stage);
    void ApplyBackground(const FTransform& Stage);
    void ApplySky(const FTransform& Stage);
    void ApplyMarker(const FMeasuredLamp& Lamp, FMatchedLamp& Matched, const FTransform& Stage);

    /** Creates a component of this actor that is not saved with the level. */
    template <typename T>
    T* CreateTransientComponent(TSubclassOf<USceneComponent> Class, const FString& Name);

    static void Remove(FMatchedLamp& Matched);

    /** Sets colour and brightness of a light that represents the lamp LampId,
     *  including the manual change of this lamp and the colour correction. The
     *  measured brightness refers to the visible light, whereas Unreal Engine
     *  multiplies its intensity by the colour. */
    void SetEmission(ULightComponent* Light, int32 LampId, const FLinearColor& Colour, double Brightness) const;

    /** True in the nDisplay program that draws the LED wall. */
    static bool IsWallProgram();

    /** Correction for red, green and blue in this program. */
    FLinearColor ChannelCorrection() const;

    /** Factor from the units of the lighting node to the scene. */
    double UnitScale() const;

    /** Position and rotation of the stage frame in the world. */
    FTransform StageTransform() const;

    /** Moves the actors of StageLayers to the lighting channel of the stage. Also
     *  finds actors that are spawned later. */
    void AssignStageChannel() const;

    /** Adds the markers to the scene captures that show selected actors only. */
    void ShowMarkersInCaptures() const;

    void UpdateStatus();

    UPROPERTY(Transient, DuplicateTransient)
    ULightingReceiver* Receiver;

    UPROPERTY(Transient, DuplicateTransient)
    TMap<int32, FMatchedLamp> Lamps;

    UPROPERTY()
    UStaticMesh* MarkerMesh;

    UPROPERTY()
    UMaterialInterface* MarkerMaterial;

    FLightingResult Result;
    float SkyScale = 1.0f;
    float SkyLuminance = 0.0f;
    double NextCheckTime = 0.0;
    FString Competitors;
};
