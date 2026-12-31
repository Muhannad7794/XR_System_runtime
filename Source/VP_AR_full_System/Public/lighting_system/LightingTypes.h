#pragma once

#include "CoreMinimal.h"

DECLARE_LOG_CATEGORY_EXTERN(LogLightMatching, Log, All);

namespace LightingSystem
{
    constexpr double CentimetresPerMetre = 100.0;

    /** Brightness of a linear Rec. 709 colour as seen by the eye. */
    inline float Luminance(const FLinearColor& Colour)
    {
        return 0.2126f * Colour.R + 0.7152f * Colour.G + 0.0722f * Colour.B;
    }
}

/** Kind of virtual light that represents a physical lamp. */
enum class EMeasuredLampType : uint8
{
    /** Large, diffuse face: LED panel, softbox, bounce board. */
    Area,
    /** Small, bright face: fresnel, open-face lamp. */
    Spot,
    /** The position is unknown, only the direction was measured. */
    Directional
};

/**
 * One lamp of lights.json. Positions are in the stage frame (origin at the start
 * position of the camera rig on the floor, X forward, Y right, Z up) in metres.
 * Photometric values are in the units of the lighting node.
 */
struct FMeasuredLamp
{
    int32 Id = 0;

    /** False: a known lamp that is currently switched off. */
    bool bOn = true;

    EMeasuredLampType Type = EMeasuredLampType::Area;
    FVector Position = FVector::ZeroVector;

    /** The light shines along X, the long side of the face lies along Y. */
    FRotator Rotation = FRotator::ZeroRotator;

    /** Long and short side of the face in metres. */
    FVector2D Size = FVector2D::ZeroVector;

    /** Full angle of the beam in degrees. 0: not known. */
    double BeamAngle = 0.0;

    /** Linear Rec. 709, strongest channel = 1. */
    FLinearColor Colour = FLinearColor::White;

    /** Strength straight ahead. */
    double Intensity = 0.0;

    /** Light arriving at the reference point of the stage. */
    double IlluminanceAtTarget = 0.0;

    /** Light arriving at the capture camera. */
    double IlluminanceAtProbe = 0.0;
};

/** Panorama of all directions in linear Rec. 709. The columns run from yaw -180
 *  to +180 degrees, the rows from straight up to straight down. The centre column
 *  looks along the X axis of the stage frame. */
struct FSkyPanorama
{
    int32 Width = 0;
    int32 Height = 0;
    TArray<FLinearColor> Pixels;

    bool IsValid() const { return Width > 1 && Height > 1 && Pixels.Num() == Width * Height; }
};

/** One complete result of the lighting node. */
struct FLightingResult
{
    int32 Sequence = INDEX_NONE;

    /** Reference point of the stage, in the stage frame, in metres. */
    FVector StageTarget = FVector::ZeroVector;

    TArray<FMeasuredLamp> Lamps;
    FSkyPanorama Sky;

    /** Reads lights.json. Returns false and a reason if the file is unusable. */
    bool ReadLights(const TArray<uint8>& Json, FString& OutError);

    /** Reads sky.exr. */
    bool ReadSky(const TArray<uint8>& Exr, FString& OutError);
};
