// Copyright 2025 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#pragma once

#include "Engine/DataAsset.h"
#include "Types/WeaponTypes.h"

#include "WeaponDataAsset.generated.h"

DECLARE_DYNAMIC_MULTICAST_DELEGATE(FOnWeaponDataPropertyChangedEvent);

/**
 * Base data asset for defining weapon parameters.
 */
UCLASS(BlueprintType)
class MODULARWEAPONSYSTEM_API UWeaponDataAsset : public UPrimaryDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	FName WeaponName = FName(TEXT("WeaponName"));

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	EFireType FireType = EFireType::Projectile;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	EFiringMode FiringMode = EFiringMode::SemiAuto;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	int32 MaxAmmo = 100;

    UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
    int32 MaxMagazineAmmo = 10;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	int32 AmmoPerShot = 1;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	bool bInfiniteAmmo = false;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	int32 BurstCount = 1;

	// Seconds to wait after a completed burst before the weapon can fire again.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon", meta = (ClampMin = "0.0"))
	float BurstPauseDuration = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	float CooldownTime = 0.1f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	FName MuzzleSocketName = "Muzzle";

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	FName LeftMuzzleSocketName = "LeftMuzzle";

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon")
	FName RightMuzzleSocketName = "RightMuzzle";


	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Common")
	FDamageData DamageData;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Common")
	FReloadData ReloadData;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Common")
	FFXData FXData;


	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Hitscan")
	float HitscanRange;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Hitscan")
	float HitscanSpread;


	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Projectile")
	EProjectileType ProjectileType;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Projectile")
	float ProjectileSpeed;

	// Base spread half-angle (degrees) applied to Projectile-type fire, mirroring HitscanSpread.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Projectile", meta = (ClampMin = "0.0"))
	float ProjectileSpread = 0.f;

	// Additional spread (degrees) added per consecutive shot within the same burst (bloom growth rate).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Projectile", meta = (ClampMin = "0.0"))
	float ProjectileSpreadBloomPerShot = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Projectile")
	FProjectileCollisionRuleConfig ProjectileCollisionRuleConfig;
	
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Projectile", meta = (ClampMin = "0.0", ClampMax = "1000.0"))
	float ProjectileLifeSpan = 10.f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Beam")
	float BeamDuration;

	// Each hit on a target with a force shield keeps that shield from recharging for at least this long, full or empty
	// shield. 0 = no suppression. Read by the game's damage path (HeliAce ApplyShieldSuppression); synced from
	// economy.js enemyWeapons.suppressionSec.
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Suppression", meta = (ClampMin = "0.0", Units = "s"))
	float ShieldSuppressionTime = 0.0f;

	// Enemy weapons only: 0 = this weapon deals the enemy's registry Damage. Above 0 = damage per shot = the level's
	// enemy damage x challenge x this value, independent of the enemy's row DamageMultiplier (a tank's secondary gun
	// hits like the enemy it was copied from). Read by HeliAce AEnemyBase::SetWeaponDamage; player weapons ignore it.
	// Synced with economy.js (tank-agl-and-mg-variants-findings REQ-1).
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Weapon|Enemy", meta = (ClampMin = "0.0"))
	float EnemyDamageMultiplier = 0.0f;

	UPROPERTY(BlueprintAssignable, BlueprintCallable)
	FOnWeaponDataPropertyChangedEvent OnWeaponDataPropertyChanged;

	virtual FPrimaryAssetId GetPrimaryAssetId() const override
	{
		static const FName PrimaryAssetType = TEXT("WeaponData");
		return FPrimaryAssetId(PrimaryAssetType, GetFName());
	}

#if WITH_EDITOR
	virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override
	{
		Super::PostEditChangeProperty(PropertyChangedEvent);
	}
#endif
};
