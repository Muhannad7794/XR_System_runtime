#include "lighting_system/LightingReceiver.h"

#include "Dom/JsonObject.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpResponse.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace LightingSystem
{
    /** Seconds until a request without an answer is given up. */
    constexpr float RequestTimeout_s = 5.0f;

    static FString StoredFile(const TCHAR* Name)
    {
        return FPaths::ProjectSavedDir() / TEXT("LightingSystem") / Name;
    }
}

void ULightingReceiver::Poll(const FString& NodeAddress, double Interval_s)
{
    const double Now = FPlatformTime::Seconds();
    if (bBusy || Now < NextRequestTime)
    {
        return;
    }
    NextRequestTime = Now + FMath::Max(Interval_s, 0.2);

    Address = NodeAddress.TrimStartAndEnd();
    while (Address.EndsWith(TEXT("/")))
    {
        Address.LeftChopInline(1);
    }
    Request(TEXT("/status"), &ULightingReceiver::OnStatus);
}

void ULightingReceiver::Refresh()
{
    CurrentSequence = INDEX_NONE;
    NextRequestTime = 0.0;
}

void ULightingReceiver::Request(const FString& Path, FHandler Handler)
{
    const TSharedRef<IHttpRequest, ESPMode::ThreadSafe> HttpRequest = FHttpModule::Get().CreateRequest();
    HttpRequest->SetURL(Address + Path);
    HttpRequest->SetVerb(TEXT("GET"));
    HttpRequest->SetTimeout(LightingSystem::RequestTimeout_s);
    HttpRequest->OnProcessRequestComplete().BindUObject(this, Handler);
    bBusy = HttpRequest->ProcessRequest();
}

bool ULightingReceiver::IsGood(const FHttpResponsePtr& Response, bool bSucceeded)
{
    return bSucceeded && Response.IsValid() && Response->GetResponseCode() == 200;
}

void ULightingReceiver::OnStatus(FHttpRequestPtr, FHttpResponsePtr Response, bool bSucceeded)
{
    bBusy = false;
    if (!IsGood(Response, bSucceeded))
    {
        OnUnreachable();
        return;
    }

    TSharedPtr<FJsonObject> Root;
    int32 Sequence = 0;
    const bool bRead = FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Response->GetContentAsString()), Root) && Root.IsValid();
    if (!bRead || !Root->TryGetNumberField(TEXT("sequence"), Sequence) || Sequence <= 0)
    {
        SetStatus(TEXT("The lighting node has no result yet. Run trigger.sh"), false);
        return;
    }
    if (Sequence == CurrentSequence)
    {
        SetStatus(FString::Printf(TEXT("Connected, result %d in use"), Sequence), false);
        return;
    }
    PendingSequence = Sequence;
    Request(FString::Printf(TEXT("/results/%d/lights.json"), Sequence), &ULightingReceiver::OnLights);
}

void ULightingReceiver::OnLights(FHttpRequestPtr, FHttpResponsePtr Response, bool bSucceeded)
{
    bBusy = false;
    if (!IsGood(Response, bSucceeded))
    {
        SetStatus(FString::Printf(TEXT("lights.json of result %d could not be downloaded"), PendingSequence), true);
        return;
    }
    PendingLights = Response->GetContent();
    Request(FString::Printf(TEXT("/results/%d/sky.exr"), PendingSequence), &ULightingReceiver::OnSky);
}

void ULightingReceiver::OnSky(FHttpRequestPtr, FHttpResponsePtr Response, bool bSucceeded)
{
    bBusy = false;
    if (!IsGood(Response, bSucceeded))
    {
        SetStatus(FString::Printf(TEXT("sky.exr of result %d could not be downloaded"), PendingSequence), true);
        return;
    }

    // An unusable result is not requested again. The previous lighting stays.
    CurrentSequence = PendingSequence;
    bStoredResultTried = true;
    FString Error;
    if (!Publish(PendingLights, Response->GetContent(), Error))
    {
        SetStatus(FString::Printf(TEXT("Result %d cannot be used: %s"), PendingSequence, *Error), true);
        return;
    }
    StoreResult(PendingLights, Response->GetContent());
    SetStatus(FString::Printf(TEXT("Connected, result %d in use"), CurrentSequence), false);
}

bool ULightingReceiver::Publish(const TArray<uint8>& Lights, const TArray<uint8>& Sky, FString& OutError)
{
    FLightingResult Result;
    if (!Result.ReadLights(Lights, OutError) || !Result.ReadSky(Sky, OutError))
    {
        return false;
    }
    OnResult.ExecuteIfBound(Result);
    return true;
}

void ULightingReceiver::OnUnreachable()
{
    if (!bStoredResultTried)
    {
        LoadStoredResult();
    }
    SetStatus(FString::Printf(TEXT("The lighting node does not answer at %s. The last known lighting stays in use"), *Address), true);
}

void ULightingReceiver::LoadStoredResult()
{
    bStoredResultTried = true;
    TArray<uint8> Lights;
    TArray<uint8> Sky;
    if (!FFileHelper::LoadFileToArray(Lights, *LightingSystem::StoredFile(TEXT("lights.json")), FILEREAD_Silent)
        || !FFileHelper::LoadFileToArray(Sky, *LightingSystem::StoredFile(TEXT("sky.exr")), FILEREAD_Silent))
    {
        return;
    }
    FString Error;
    if (Publish(Lights, Sky, Error))
    {
        UE_LOG(LogLightMatching, Log, TEXT("The stored result of an earlier session is in use."));
    }
    else
    {
        UE_LOG(LogLightMatching, Warning, TEXT("The stored result cannot be used: %s"), *Error);
    }
}

void ULightingReceiver::StoreResult(const TArray<uint8>& Lights, const TArray<uint8>& Sky) const
{
    if (!FFileHelper::SaveArrayToFile(Lights, *LightingSystem::StoredFile(TEXT("lights.json")))
        || !FFileHelper::SaveArrayToFile(Sky, *LightingSystem::StoredFile(TEXT("sky.exr"))))
    {
        UE_LOG(LogLightMatching, Warning, TEXT("The result could not be stored in Saved/LightingSystem."));
    }
}

void ULightingReceiver::SetStatus(const FString& Text, bool bProblem)
{
    if (Text == Status)
    {
        return;
    }
    Status = Text;
    if (bProblem)
    {
        UE_LOG(LogLightMatching, Warning, TEXT("%s."), *Status);
    }
    else
    {
        UE_LOG(LogLightMatching, Log, TEXT("%s."), *Status);
    }
}
