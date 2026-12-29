#include "calibration_system/SpatialCalibration.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogSpatialCalibration, Log, All);

namespace
{
    // Iterations of the lens inversion. MF_PlateLensCorrection uses the same.
    constexpr int32 LensIterations = 5;

    /** Reads values from one JSON object and collects the names of all fields
     *  that are missing or have the wrong form. */
    struct FFieldReader
    {
        const FJsonObject& Object;
        FString Missing;

        explicit FFieldReader(const FJsonObject& InObject) : Object(InObject) {}

        void AddMissing(const TCHAR* Name)
        {
            if (!Missing.IsEmpty())
            {
                Missing += TEXT(", ");
            }
            Missing += Name;
        }

        double Number(const TCHAR* Name)
        {
            double Value = 0.0;
            if (!Object.TryGetNumberField(Name, Value))
            {
                AddMissing(Name);
            }
            return Value;
        }

        TArray<double> Numbers(const TCHAR* Name, int32 Count)
        {
            TArray<double> Result;
            const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
            if (Object.TryGetArrayField(Name, Values) && Values->Num() == Count)
            {
                for (const TSharedPtr<FJsonValue>& Entry : *Values)
                {
                    double Value = 0.0;
                    if (Entry.IsValid() && Entry->TryGetNumber(Value))
                    {
                        Result.Add(Value);
                    }
                }
            }
            if (Result.Num() != Count)
            {
                AddMissing(Name);
                Result.Init(0.0, Count);
            }
            return Result;
        }

        FVector Vector(const TCHAR* Name)
        {
            const TArray<double> V = Numbers(Name, 3);
            return FVector(V[0], V[1], V[2]);
        }

        FVector Fields(const TCHAR* Name, const TCHAR* A, const TCHAR* B, const TCHAR* C)
        {
            FVector Result = FVector::ZeroVector;
            const TSharedPtr<FJsonObject>* Child = nullptr;
            if (!Object.TryGetObjectField(Name, Child)
                || !(*Child)->TryGetNumberField(A, Result.X)
                || !(*Child)->TryGetNumberField(B, Result.Y)
                || !(*Child)->TryGetNumberField(C, Result.Z))
            {
                AddMissing(Name);
            }
            return Result;
        }
    };

    /** A rotation has perpendicular rows of length 1 and does not mirror. */
    bool IsRotation(const FVector& Row0, const FVector& Row1, const FVector& Row2)
    {
        constexpr double Tolerance = 1.0e-3;
        return FMath::Abs(Row0.Size() - 1.0) < Tolerance
            && FMath::Abs(Row1.Size() - 1.0) < Tolerance
            && (FVector::CrossProduct(Row0, Row1) - Row2).Size() < Tolerance;
    }
}

USpatialCalibration::USpatialCalibration()
{
    JsonFile.FilePath = TEXT("Calibration/spatial_calibration.json");
}

FString USpatialCalibration::GetFullPath() const
{
    return FPaths::IsRelative(JsonFile.FilePath)
        ? FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), JsonFile.FilePath)
        : JsonFile.FilePath;
}

void USpatialCalibration::ImportFromJson()
{
    const FString Path = GetFullPath();
    auto Fail = [this, &Path](const FString& Reason)
    {
        ImportStatus = FString::Printf(TEXT("FAILED: %s"), *Reason);
        UE_LOG(LogSpatialCalibration, Error, TEXT("%s was not imported. %s The previous values are kept."), *Path, *Reason);
    };

    FString Text;
    if (!FFileHelper::LoadFileToString(Text, *Path))
    {
        Fail(TEXT("The file does not exist or cannot be read."));
        return;
    }

    TSharedPtr<FJsonObject> Root;
    const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
    if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
    {
        Fail(TEXT("The file is not valid JSON."));
        return;
    }

    const TSharedPtr<FJsonObject>* Runtime = nullptr;
    if (!Root->TryGetObjectField(TEXT("runtime"), Runtime))
    {
        Fail(TEXT("The block 'runtime' is missing. The file has to be written by stereo_calibrate.py."));
        return;
    }

    // All values are read and checked first, so a bad file changes nothing.
    FFieldReader Values(**Runtime);
    const int32 Width = FMath::RoundToInt32(Values.Number(TEXT("ImageWidth")));
    const int32 Height = FMath::RoundToInt32(Values.Number(TEXT("ImageHeight")));
    const FVector2D NewPlateFocal(Values.Number(TEXT("Plate_FX")), Values.Number(TEXT("Plate_FY")));
    const FVector2D NewPlateCentre(Values.Number(TEXT("Plate_CX")), Values.Number(TEXT("Plate_CY")));
    const TArray<double> Distortion = Values.Numbers(TEXT("Plate_Distortion_k1_k2_p1_p2_k3"), 5);
    const FVector2D NewDepthFocal(Values.Number(TEXT("ZED_FX")), Values.Number(TEXT("ZED_FY")));
    const FVector2D NewDepthCentre(Values.Number(TEXT("ZED_CX")), Values.Number(TEXT("ZED_CY")));
    const FVector Row0 = Values.Vector(TEXT("R_Row0"));
    const FVector Row1 = Values.Vector(TEXT("R_Row1"));
    const FVector Row2 = Values.Vector(TEXT("R_Row2"));
    const FVector NewTranslation = Values.Vector(TEXT("T_Metres"));
    const FVector Location = Values.Fields(TEXT("lens_offset_location_cm"), TEXT("X"), TEXT("Y"), TEXT("Z"));
    const FVector Angles = Values.Fields(TEXT("lens_offset_rotation_deg"), TEXT("Pitch"), TEXT("Yaw"), TEXT("Roll"));

    if (!Values.Missing.IsEmpty())
    {
        Fail(FString::Printf(TEXT("Missing or invalid fields: %s."), *Values.Missing));
        return;
    }
    if (Width <= 0 || Height <= 0 || NewPlateFocal.X <= 0.0 || NewPlateFocal.Y <= 0.0 || NewDepthFocal.X <= 0.0 || NewDepthFocal.Y <= 0.0)
    {
        Fail(TEXT("Image size and focal lengths must be positive."));
        return;
    }
    if (!IsRotation(Row0, Row1, Row2))
    {
        Fail(TEXT("R_Row0 to R_Row2 are not a rotation matrix."));
        return;
    }

    Modify();
    ImageWidth = Width;
    ImageHeight = Height;
    PlateFocal = NewPlateFocal;
    PlateCentre = NewPlateCentre;
    PlateRadial = FVector(Distortion[0], Distortion[1], Distortion[4]);
    PlateTangential = FVector2D(Distortion[2], Distortion[3]);
    DepthFocal = NewDepthFocal;
    DepthCentre = NewDepthCentre;
    RotationRow0 = Row0;
    RotationRow1 = Row1;
    RotationRow2 = Row2;
    Translation = NewTranslation;
    LensOffsetLocation = Location;
    LensOffsetRotation = FRotator(Angles.X, Angles.Y, Angles.Z);

    Source = TEXT("unknown");
    const TSharedPtr<FJsonObject>* Meta = nullptr;
    if (Root->TryGetObjectField(TEXT("meta"), Meta))
    {
        FString Dataset, Method, Time;
        (*Meta)->TryGetStringField(TEXT("dataset"), Dataset);
        (*Meta)->TryGetStringField(TEXT("method"), Method);
        (*Meta)->TryGetStringField(TEXT("timestamp"), Time);
        Source = FString::Printf(TEXT("%s, method %s, %s"), *Dataset, *Method, *Time);
    }
    ImportedHash = LexToString(FMD5Hash::HashFile(*Path));
    ImportStatus = TEXT("OK. Save this asset to keep the values.");
    MarkPackageDirty();
    UE_LOG(LogSpatialCalibration, Log, TEXT("Imported %s (%s)."), *Path, *Source);
}

bool USpatialCalibration::IsOutdated() const
{
    const FString Path = GetFullPath();
    return FPaths::FileExists(Path) && LexToString(FMD5Hash::HashFile(*Path)) != ImportedHash;
}

FVector2D USpatialCalibration::PixelToRay(double PixelX, double PixelY, bool bUndistort) const
{
    const double Xd = (PixelX - PlateCentre.X) / PlateFocal.X;
    const double Yd = (PixelY - PlateCentre.Y) / PlateFocal.Y;
    if (!bUndistort)
    {
        return FVector2D(Xd, Yd);
    }

    // The distortion model gives distorted from undistorted positions. Its
    // inverse has no formula, so the undistorted position is refined step by step.
    const double P1 = PlateTangential.X;
    const double P2 = PlateTangential.Y;
    double X = Xd;
    double Y = Yd;
    for (int32 i = 0; i < LensIterations; ++i)
    {
        const double R2 = X * X + Y * Y;
        const double Radial = 1.0 + R2 * (PlateRadial.X + R2 * (PlateRadial.Y + R2 * PlateRadial.Z));
        const double Dx = 2.0 * P1 * X * Y + P2 * (R2 + 2.0 * X * X);
        const double Dy = P1 * (R2 + 2.0 * Y * Y) + 2.0 * P2 * X * Y;
        X = (Xd - Dx) / Radial;
        Y = (Yd - Dy) / Radial;
    }
    return FVector2D(X, Y);
}

#if WITH_EDITOR
void USpatialCalibration::PostEditChangeProperty(FPropertyChangedEvent& Event)
{
    Super::PostEditChangeProperty(Event);
    if (Event.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(USpatialCalibration, JsonFile))
    {
        ImportFromJson();
    }
}
#endif
