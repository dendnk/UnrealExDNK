// Copyright 2026 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#pragma once

#include "CoreMinimal.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ProfilingDebugging/CsvProfiler.h"

class UActorComponent;

#if CSV_PROFILER_STATS
/** CSV columns WeaponSystem/Projectiles, /PlayerWeapons and /OtherWeapons: game-thread ms per frame. */
CSV_DECLARE_CATEGORY_MODULE_EXTERN(MODULARWEAPONSYSTEM_API, WeaponSystem);

/**
 * Game-thread time of a weapon component's tick or shot: a CSV column (the player's weapons apart from everybody else's) and
 * a trace scope "Weapon <owner class>.<component>". Nested scopes count once, for the outermost weapon. Game thread only.
 */
class MODULARWEAPONSYSTEM_API FWeaponCostScope
{
public:
	explicit FWeaponCostScope(const UActorComponent& Weapon);
	~FWeaponCostScope();
	UE_NONCOPYABLE(FWeaponCostScope);

private:
	/** Null inside another scope. */
	const char* StatName = nullptr;
	bool bTraced = false;
};

#define WEAPON_COST_SCOPE(Weapon) const FWeaponCostScope WeaponCostScope(Weapon)
#else
#define WEAPON_COST_SCOPE(Weapon)
#endif
