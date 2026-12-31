#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "BackgroundLightingRule.generated.h"

struct FLightingResult;

/** One distant light of the background, in the stage frame. */
struct FBackgroundLight
{
    /** Id of the lamp that it represents. */
    int32 LampId = 0;

    /** Direction in which the light travels. */
    FVector Direction = FVector::ForwardVector;

    FLinearColor Colour = FLinearColor::White;

    /** In the units of the lighting node. */
    double Illuminance = 0.0;

    /** Apparent size of the lamp in degrees. Larger values give softer shadows. */
    double SourceAngle = 0.0;

    bool bCastShadows = false;
};

/**
 * UBackgroundLightingRule
 *
 * Decides how the measured lamps light the background, that is everything outside
 * the stage. The rule only calculates the lights, ALightMatchingActor creates
 * them. A different behaviour is added as a new subclass and selected in the
 * actor, without changes to the receiver or to the lights of the stage.
 */
UCLASS(Abstract, EditInlineNew, DefaultToInstanced, CollapseCategories)
class VP_AR_FULL_SYSTEM_API UBackgroundLightingRule : public UObject
{
    GENERATED_BODY()

public:
    virtual TArray<FBackgroundLight> Evaluate(const FLightingResult& Result) const
    {
        return TArray<FBackgroundLight>();
    }
};

/**
 * UMatchedBackgroundRule
 *
 * Every lamp becomes a distant light with parallel rays. It has the colour, the
 * direction and the brightness that the lamp has at the reference point of the
 * stage (stage_target_m of the lighting node). Unlike the light of the lamp, it
 * does not become weaker with distance, so the whole background is lit like the
 * stage. Walls and ceilings of the background block it.
 */
UCLASS(meta = (DisplayName = "Match The Stage"))
class VP_AR_FULL_SYSTEM_API UMatchedBackgroundRule : public UBackgroundLightingRule
{
    GENERATED_BODY()

public:
    /** Number of lamps that cast shadows in the background, strongest first. Each
     *  one costs rendering time on the LED wall. */
    UPROPERTY(EditAnywhere, Category = "Background", meta = (ClampMin = "0", ClampMax = "8"))
    int32 ShadowCastingLamps = 2;

    /** Optional: ids of lamps that light only the stage. */
    UPROPERTY(EditAnywhere, Category = "Background", AdvancedDisplay)
    TArray<int32> StageOnlyLamps;

    virtual TArray<FBackgroundLight> Evaluate(const FLightingResult& Result) const override;
};
