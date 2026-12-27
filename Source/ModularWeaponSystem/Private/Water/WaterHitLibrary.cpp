// Copyright 2025 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#include "Water/WaterHitLibrary.h"

#include "Components/PrimitiveComponent.h"
#include "NiagaraComponent.h"
#include "NiagaraFunctionLibrary.h"
#include "TimerManager.h"

const FName UWaterHitLibrary::WaterTag(TEXT("Water"));

bool UWaterHitLibrary::IsWaterComponent(const UPrimitiveComponent* Component)
{
	return IsValid(Component) && Component->ComponentHasTag(WaterTag);
}

bool UWaterHitLibrary::IsWaterHit(const FHitResult& Hit)
{
	return IsWaterComponent(Hit.GetComponent());
}

FVector UWaterHitLibrary::ProjectOntoWaterSurface(const UPrimitiveComponent* WaterComponent, const FVector& Location)
{
	if (!IsValid(WaterComponent))
	{
		return Location;
	}

	const FBoxSphereBounds& Bounds = WaterComponent->Bounds;
	return FVector(Location.X, Location.Y, Bounds.Origin.Z + Bounds.BoxExtent.Z);
}

UNiagaraComponent* UWaterHitLibrary::SpawnWaterEffect(const UObject* WorldContextObject, UNiagaraSystem* System,
                                                      const FVector& Location)
{
	if (System == nullptr || WorldContextObject == nullptr)
	{
		return nullptr;
	}

	UNiagaraComponent* Effect = UNiagaraFunctionLibrary::SpawnSystemAtLocation(WorldContextObject, System, Location,
		FRotator::ZeroRotator, FVector(1.0f), /*bAutoDestroy=*/true, /*bAutoActivate=*/true, ENCPoolMethod::None);

	// A looping system (e.g. the NatureWaterFX impacts) would play forever. Stop it spawning shortly after the impact so
	// the particles already in the air fade out and the component destroys itself; one-shot systems play out. Not pooled:
	// a pooled component could be reused by the next impact before this timer fires and get stopped early.
	constexpr float WaterEffectSpawnDuration = 0.75f;
	UWorld* World = Effect != nullptr && System->IsLooping() ? Effect->GetWorld() : nullptr;
	if (World != nullptr)
	{
		FTimerHandle StopHandle;
		World->GetTimerManager().SetTimer(StopHandle, FTimerDelegate::CreateWeakLambda(Effect, [Effect]()
			{
				Effect->Deactivate();
			}), WaterEffectSpawnDuration, false);
	}
	return Effect;
}
