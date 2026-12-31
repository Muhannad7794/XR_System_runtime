#include "lighting_system/SkyCubemap.h"

#include "lighting_system/LightingTypes.h"

#include "Engine/TextureCube.h"
#include "Math/Float16Color.h"
#include "TextureResource.h"
#include "UObject/Package.h"

namespace LightingSystem
{
    /** Direction of a point on a cube side. U runs to the right and V down, both
     *  from -1 to 1. The order and orientation of the sides are defined by the
     *  graphics hardware. */
    static FVector CubeDirection(int32 Face, double U, double V)
    {
        switch (Face)
        {
        case 0: return FVector(1.0, -V, -U);
        case 1: return FVector(-1.0, -V, U);
        case 2: return FVector(U, 1.0, V);
        case 3: return FVector(U, -1.0, -V);
        case 4: return FVector(U, -V, 1.0);
        default: return FVector(-U, -V, -1.0);
        }
    }

    /** Reads the panorama in a direction, interpolated between four pixels. */
    static FLinearColor SamplePanorama(const FSkyPanorama& Panorama, const FVector& Direction)
    {
        const double Yaw = FMath::Atan2(Direction.Y, Direction.X);
        const double Pitch = FMath::Asin(FMath::Clamp(Direction.Z, -1.0, 1.0));
        const double X = (Yaw / (2.0 * UE_DOUBLE_PI) + 0.5) * Panorama.Width - 0.5;
        const double Y = (0.5 - Pitch / UE_DOUBLE_PI) * Panorama.Height - 0.5;

        const int32 X0 = FMath::FloorToInt32(X);
        const int32 Y0 = FMath::FloorToInt32(Y);
        const float FractionX = static_cast<float>(X - X0);
        const float FractionY = static_cast<float>(Y - Y0);
        auto Pixel = [&Panorama](int32 Column, int32 Row) -> const FLinearColor&
        {
            // The left and right edge meet, the upper and lower edge do not.
            Column = (Column % Panorama.Width + Panorama.Width) % Panorama.Width;
            Row = FMath::Clamp(Row, 0, Panorama.Height - 1);
            return Panorama.Pixels[Row * Panorama.Width + Column];
        };
        const FLinearColor Upper = FMath::Lerp(Pixel(X0, Y0), Pixel(X0 + 1, Y0), FractionX);
        const FLinearColor Lower = FMath::Lerp(Pixel(X0, Y0 + 1), Pixel(X0 + 1, Y0 + 1), FractionX);
        return FMath::Lerp(Upper, Lower, FractionY);
    }
}

FSkyCubemap BuildSkyCubemap(const FSkyPanorama& Panorama, const FQuat& StageRotation, int32 FaceSize)
{
    FSkyCubemap Result;
    if (!Panorama.IsValid())
    {
        return Result;
    }

    float Highest = 0.0f;
    double WeightSum = 0.0;
    double LuminanceSum = 0.0;
    for (int32 Row = 0; Row < Panorama.Height; ++Row)
    {
        // Rows near the top and bottom cover a smaller part of the sphere.
        const double Weight = FMath::Sin(UE_DOUBLE_PI * (Row + 0.5) / Panorama.Height);
        for (int32 Column = 0; Column < Panorama.Width; ++Column)
        {
            const FLinearColor& Pixel = Panorama.Pixels[Row * Panorama.Width + Column];
            Highest = FMath::Max(Highest, FMath::Max3(Pixel.R, Pixel.G, Pixel.B));
            LuminanceSum += Weight * LightingSystem::Luminance(Pixel);
            WeightSum += Weight;
        }
    }
    Result.Scale = Highest > 0.0f ? Highest : 1.0f;
    Result.MeanLuminance = static_cast<float>(LuminanceSum / WeightSum);

    TArray<FFloat16Color> Pixels;
    Pixels.SetNumUninitialized(6 * FaceSize * FaceSize);
    int32 Index = 0;
    for (int32 Face = 0; Face < 6; ++Face)
    {
        for (int32 Row = 0; Row < FaceSize; ++Row)
        {
            const double V = 2.0 * (Row + 0.5) / FaceSize - 1.0;
            for (int32 Column = 0; Column < FaceSize; ++Column)
            {
                const double U = 2.0 * (Column + 0.5) / FaceSize - 1.0;
                const FVector World = LightingSystem::CubeDirection(Face, U, V).GetSafeNormal();
                FLinearColor Colour = LightingSystem::SamplePanorama(Panorama, StageRotation.UnrotateVector(World));
                Colour /= Result.Scale;
                Colour.A = 1.0f;
                Pixels[Index++] = FFloat16Color(Colour);
            }
        }
    }

    UTextureCube* Texture = NewObject<UTextureCube>(GetTransientPackage(), NAME_None, RF_Transient);
    Texture->SRGB = false;
    Texture->CompressionSettings = TC_HDR;
    Texture->Filter = TF_Bilinear;
    Texture->NeverStream = true;

    FTexturePlatformData* Data = new FTexturePlatformData();
    Data->SizeX = FaceSize;
    Data->SizeY = FaceSize;
    Data->PixelFormat = PF_FloatRGBA;
    Data->SetIsCubemap(true);
    Data->SetNumSlices(6);

    FTexture2DMipMap* Mip = new FTexture2DMipMap();
    Mip->SizeX = static_cast<uint16>(FaceSize);
    Mip->SizeY = static_cast<uint16>(FaceSize);
    Mip->SizeZ = 1;
    Data->Mips.Add(Mip);

    const int64 Bytes = static_cast<int64>(Pixels.Num()) * sizeof(FFloat16Color);
    Mip->BulkData.Lock(LOCK_READ_WRITE);
    FMemory::Memcpy(Mip->BulkData.Realloc(Bytes), Pixels.GetData(), Bytes);
    Mip->BulkData.Unlock();

    Texture->SetPlatformData(Data);
    Texture->UpdateResource();
    Result.Texture = Texture;
    return Result;
}
