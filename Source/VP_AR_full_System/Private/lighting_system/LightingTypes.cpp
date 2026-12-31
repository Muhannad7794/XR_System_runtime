#include "lighting_system/LightingTypes.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "ImageCore.h"
#include "Misc/FileHelper.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

DEFINE_LOG_CATEGORY(LogLightMatching);

namespace LightingSystem
{
    /** Version of lights.json that this code reads. */
    constexpr int32 SupportedFormat = 2;

    /** Reads an array of numbers. Returns false if it is missing, null or has
     *  another length. */
    static bool ReadNumbers(const FJsonObject& Object, const TCHAR* Name, int32 Count, TArray<double>& Out)
    {
        const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
        if (!Object.TryGetArrayField(Name, Values) || Values->Num() != Count)
        {
            return false;
        }
        Out.Reset();
        for (const TSharedPtr<FJsonValue>& Value : *Values)
        {
            double Number = 0.0;
            if (!Value.IsValid() || !Value->TryGetNumber(Number))
            {
                return false;
            }
            Out.Add(Number);
        }
        return true;
    }

    static bool ReadVector(const FJsonObject& Object, const TCHAR* Name, FVector& Out)
    {
        TArray<double> Numbers;
        if (!ReadNumbers(Object, Name, 3, Numbers))
        {
            return false;
        }
        Out = FVector(Numbers[0], Numbers[1], Numbers[2]);
        return true;
    }

    /** Reads the tilt of the face. If it was not measured, the assumed direction
     *  of the light is used. */
    static bool ReadRotation(const FJsonObject& Object, FRotator& Out)
    {
        const TSharedPtr<FJsonObject>* Angles = nullptr;
        if (Object.TryGetObjectField(TEXT("rotation_deg"), Angles) && Angles->IsValid())
        {
            double Yaw = 0.0;
            double Pitch = 0.0;
            double Roll = 0.0;
            if ((*Angles)->TryGetNumberField(TEXT("yaw"), Yaw)
                && (*Angles)->TryGetNumberField(TEXT("pitch"), Pitch)
                && (*Angles)->TryGetNumberField(TEXT("roll"), Roll))
            {
                Out = FRotator(Pitch, Yaw, Roll);
                return true;
            }
        }
        FVector Aim;
        if (ReadVector(Object, TEXT("aim_direction"), Aim) && !Aim.IsNearlyZero())
        {
            Out = Aim.Rotation();
            return true;
        }
        return false;
    }

    static bool ReadLamp(const FJsonObject& Object, FMeasuredLamp& Out)
    {
        FString Type;
        if (!Object.TryGetNumberField(TEXT("id"), Out.Id) || !Object.TryGetStringField(TEXT("type"), Type))
        {
            return false;
        }
        if (Type == TEXT("area"))
        {
            Out.Type = EMeasuredLampType::Area;
        }
        else if (Type == TEXT("spot"))
        {
            Out.Type = EMeasuredLampType::Spot;
        }
        else if (Type == TEXT("directional"))
        {
            Out.Type = EMeasuredLampType::Directional;
        }
        else
        {
            return false;
        }

        const bool bHasPosition = ReadVector(Object, TEXT("position_m"), Out.Position);
        if (!bHasPosition && Out.Type != EMeasuredLampType::Directional)
        {
            return false;
        }

        // A lamp that is switched off has no photometric values.
        Object.TryGetBoolField(TEXT("on"), Out.bOn);
        if (!Out.bOn)
        {
            return true;
        }

        if (!ReadRotation(Object, Out.Rotation))
        {
            return false;
        }
        TArray<double> Numbers;
        if (ReadNumbers(Object, TEXT("size_m"), 2, Numbers))
        {
            Out.Size = FVector2D(Numbers[0], Numbers[1]);
        }
        if (ReadNumbers(Object, TEXT("colour_rgb"), 3, Numbers))
        {
            Out.Colour = FLinearColor(
                static_cast<float>(Numbers[0]), static_cast<float>(Numbers[1]), static_cast<float>(Numbers[2]));
        }
        Object.TryGetNumberField(TEXT("beam_angle_deg"), Out.BeamAngle);
        Object.TryGetNumberField(TEXT("intensity"), Out.Intensity);
        Object.TryGetNumberField(TEXT("illuminance_at_target"), Out.IlluminanceAtTarget);
        Object.TryGetNumberField(TEXT("illuminance_at_probe"), Out.IlluminanceAtProbe);
        return true;
    }
}

bool FLightingResult::ReadLights(const TArray<uint8>& Json, FString& OutError)
{
    FString Text;
    FFileHelper::BufferToString(Text, Json.GetData(), Json.Num());

    TSharedPtr<FJsonObject> Root;
    if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root.IsValid())
    {
        OutError = TEXT("lights.json is not a valid JSON file");
        return false;
    }

    int32 Version = 0;
    Root->TryGetNumberField(TEXT("format_version"), Version);
    if (Version != LightingSystem::SupportedFormat)
    {
        OutError = FString::Printf(TEXT("lights.json has format %d, this project reads format %d"), Version, LightingSystem::SupportedFormat);
        return false;
    }

    Root->TryGetNumberField(TEXT("sequence"), Sequence);
    LightingSystem::ReadVector(*Root, TEXT("stage_target_m"), StageTarget);

    bool bCalibrated = false;
    if (Root->TryGetBoolField(TEXT("pose_calibrated"), bCalibrated) && !bCalibrated)
    {
        UE_LOG(LogLightMatching, Warning, TEXT("The capture camera is not calibrated. Directions and positions of the lamps are wrong."));
    }

    Lamps.Reset();
    const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
    if (!Root->TryGetArrayField(TEXT("lights"), Entries))
    {
        OutError = TEXT("lights.json has no list of lights");
        return false;
    }
    for (const TSharedPtr<FJsonValue>& Entry : *Entries)
    {
        const TSharedPtr<FJsonObject>* Object = nullptr;
        FMeasuredLamp Lamp;
        if (Entry.IsValid() && Entry->TryGetObject(Object) && LightingSystem::ReadLamp(**Object, Lamp))
        {
            Lamps.Add(Lamp);
        }
        else
        {
            UE_LOG(LogLightMatching, Warning, TEXT("An entry of lights.json is incomplete and was left out."));
        }
    }
    return true;
}

bool FLightingResult::ReadSky(const TArray<uint8>& Exr, FString& OutError)
{
    IImageWrapperModule& Module = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
    FImage Decoded;
    if (!Module.DecompressImage(Exr.GetData(), Exr.Num(), Decoded))
    {
        OutError = TEXT("sky.exr could not be decoded");
        return false;
    }

    FImage Linear;
    Decoded.CopyTo(Linear, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
    const TArrayView64<FLinearColor> Source = Linear.AsRGBA32F();

    Sky.Width = static_cast<int32>(Linear.SizeX);
    Sky.Height = static_cast<int32>(Linear.SizeY);
    Sky.Pixels.SetNumUninitialized(Sky.Width * Sky.Height);
    if (Source.Num() < Sky.Pixels.Num())
    {
        OutError = TEXT("sky.exr is incomplete");
        return false;
    }
    for (int32 Index = 0; Index < Sky.Pixels.Num(); ++Index)
    {
        // A single invalid pixel would spread over the whole filtered sky.
        const FLinearColor& Pixel = Source[Index];
        const bool bFinite = FMath::IsFinite(Pixel.R) && FMath::IsFinite(Pixel.G) && FMath::IsFinite(Pixel.B);
        Sky.Pixels[Index] = bFinite
            ? FLinearColor(FMath::Max(Pixel.R, 0.0f), FMath::Max(Pixel.G, 0.0f), FMath::Max(Pixel.B, 0.0f), 1.0f)
            : FLinearColor::Black;
    }
    if (!Sky.IsValid())
    {
        OutError = TEXT("sky.exr is empty");
        return false;
    }
    return true;
}
