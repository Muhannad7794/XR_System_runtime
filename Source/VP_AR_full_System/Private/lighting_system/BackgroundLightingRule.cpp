#include "lighting_system/BackgroundLightingRule.h"

#include "lighting_system/LightingTypes.h"

TArray<FBackgroundLight> UMatchedBackgroundRule::Evaluate(const FLightingResult& Result) const
{
    TArray<FBackgroundLight> Lights;
    for (const FMeasuredLamp& Lamp : Result.Lamps)
    {
        // Lamps without a position already are distant lights of the whole scene.
        if (!Lamp.bOn || Lamp.Type == EMeasuredLampType::Directional
            || Lamp.IlluminanceAtTarget <= 0.0 || StageOnlyLamps.Contains(Lamp.Id))
        {
            continue;
        }
        const FVector ToTarget = Result.StageTarget - Lamp.Position;
        const double Distance = ToTarget.Size();
        if (Distance < 0.01)
        {
            continue;
        }

        FBackgroundLight Light;
        Light.LampId = Lamp.Id;
        Light.Direction = ToTarget / Distance;
        Light.Colour = Lamp.Colour;
        Light.Illuminance = Lamp.IlluminanceAtTarget;
        Light.SourceAngle = FMath::RadiansToDegrees(2.0 * FMath::Atan(0.5 * Lamp.Size.GetMax() / Distance));
        Lights.Add(Light);
    }

    Lights.Sort([](const FBackgroundLight& A, const FBackgroundLight& B) { return A.Illuminance > B.Illuminance; });
    for (int32 Index = 0; Index < Lights.Num(); ++Index)
    {
        Lights[Index].bCastShadows = Index < ShadowCastingLamps;
    }
    return Lights;
}
