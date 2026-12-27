// Copyright 2026 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#include "Diagnostics/WeaponCostScope.h"

#if CSV_PROFILER_STATS

#include "Components/ActorComponent.h"
#include "GameFramework/Pawn.h"

CSV_DEFINE_CATEGORY_MODULE(MODULARWEAPONSYSTEM_API, WeaponSystem, true);

namespace
{
	int32 GWeaponCostDepth = 0;
}

FWeaponCostScope::FWeaponCostScope(const UActorComponent& Weapon)
{
	if (GWeaponCostDepth++ > 0)
	{
		return;
	}
	const AActor* Owner = Weapon.GetOwner();
	const APawn* Pawn = Cast<APawn>(Owner);
	StatName = Pawn != nullptr && Pawn->IsPlayerControlled() ? "PlayerWeapons" : "OtherWeapons";
	FCsvProfiler::BeginStat(StatName, CSV_CATEGORY_INDEX(WeaponSystem));
#if CPUPROFILERTRACE_ENABLED
	if (UE_TRACE_CHANNELEXPR_IS_ENABLED(CpuChannel))
	{
		bTraced = true;
		const FString Name = FString::Printf(TEXT("Weapon %s.%s"), Owner != nullptr ? *Owner->GetClass()->GetName() : TEXT("-"), *Weapon.GetName());
		FCpuProfilerTrace::OutputBeginDynamicEvent(*Name, __FILE__, __LINE__);
	}
#endif
}

FWeaponCostScope::~FWeaponCostScope()
{
	--GWeaponCostDepth;
	if (StatName == nullptr)
	{
		return;
	}
#if CPUPROFILERTRACE_ENABLED
	if (bTraced)
	{
		FCpuProfilerTrace::OutputEndEvent();
	}
#endif
	FCsvProfiler::EndStat(StatName, CSV_CATEGORY_INDEX(WeaponSystem));
}

#endif
