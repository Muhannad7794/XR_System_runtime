#pragma once

#include "CoreMinimal.h"
#include "Interfaces/IHttpRequest.h"
#include "UObject/Object.h"
#include "lighting_system/LightingTypes.h"
#include "LightingReceiver.generated.h"

DECLARE_DELEGATE_OneParam(FOnLightingResult, const FLightingResult&);

/**
 * ULightingReceiver
 *
 * Fetches the measured lighting from the lighting node (XR_System_Lighting).
 *
 * The node does not send data by itself. It is asked at regular intervals for the
 * number of its last result. If the number has changed, lights.json and sky.exr
 * of that result are downloaded, and OnResult is called once both are complete.
 *
 * The last result is stored in Saved/LightingSystem. If the node cannot be
 * reached at the start, the stored result is used, so that the scene is lit
 * without the node.
 */
UCLASS()
class VP_AR_FULL_SYSTEM_API ULightingReceiver : public UObject
{
    GENERATED_BODY()

public:
    /** Called with every new result. */
    FOnLightingResult OnResult;

    /** Asks the node for a new result, at most once per interval. Has to be called
     *  regularly.
     *  NodeAddress   for example http://192.168.50.66:8080
     *  Interval_s    seconds between two requests */
    void Poll(const FString& NodeAddress, double Interval_s);

    /** Uses the next answer of the node again, even if its number is known. */
    void Refresh();

    /** State of the connection in words. */
    const FString& GetStatus() const { return Status; }

private:
    using FHandler = void (ULightingReceiver::*)(FHttpRequestPtr, FHttpResponsePtr, bool);

    void Request(const FString& Path, FHandler Handler);
    static bool IsGood(const FHttpResponsePtr& Response, bool bSucceeded);

    void OnStatus(FHttpRequestPtr Request, FHttpResponsePtr Response, bool bSucceeded);
    void OnLights(FHttpRequestPtr Request, FHttpResponsePtr Response, bool bSucceeded);
    void OnSky(FHttpRequestPtr Request, FHttpResponsePtr Response, bool bSucceeded);

    /** Decodes both files and reports the result. */
    bool Publish(const TArray<uint8>& Lights, const TArray<uint8>& Sky, FString& OutError);

    void OnUnreachable();
    void LoadStoredResult();
    void StoreResult(const TArray<uint8>& Lights, const TArray<uint8>& Sky) const;

    /** Changes the status and writes it to the log once. */
    void SetStatus(const FString& Text, bool bProblem);

    FString Address;
    FString Status = TEXT("Waiting for the lighting node");
    double NextRequestTime = 0.0;
    bool bBusy = false;
    bool bStoredResultTried = false;

    /** Number of the result in use, and of the one being downloaded. */
    int32 CurrentSequence = INDEX_NONE;
    int32 PendingSequence = INDEX_NONE;
    TArray<uint8> PendingLights;
};
