// Copyright 2025 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#include "Components/WeaponComponentBase.h"
#include "Blueprint/UserWidget.h"
#include "Diagnostics/WeaponCostScope.h"
#include "GameFramework/ProjectileMovementComponent.h"
#include "HAL/IConsoleManager.h"
#include "Impact/WeaponSystemHitSettings.h"
#include "Interfaces/IWeaponUserInterface.h"
#include "Kismet/GameplayStatics.h"
#include "NiagaraFunctionLibrary.h"
#include "Projectiles/ProjectileBase.h"
#include "Projectiles/ProjectileCollisionRuleUtils.h"
#include "UnrealExDNKUtils.h"
#include "Water/WaterHitLibrary.h"
#include "Water/WaterImpactThrottle.h"
#include "Water/WeaponSystemWaterSettings.h"

namespace
{
	// Hitscan hit on the water: the bullet water puff instead of ImpactFX, at most one per weapon per
	// BulletWaterImpactMinInterval (HeliAce specs/implementing-water-surface-and-splash REQ-10).
	void SpawnHitscanWaterPuff(UActorComponent* Weapon, const FHitResult& Hit)
	{
		UWorld* World = Weapon != nullptr ? Weapon->GetWorld() : nullptr;
		if (World == nullptr)
		{
			return;
		}

		const UWeaponSystemWaterSettings* Settings = UWeaponSystemWaterSettings::Get();
		UWaterImpactThrottle* Throttle = World->GetSubsystem<UWaterImpactThrottle>();
		if (Throttle != nullptr && !Throttle->TryConsume(Weapon, Settings->BulletWaterImpactMinInterval))
		{
			return;
		}

		const FVector SurfacePoint = UWaterHitLibrary::ProjectOntoWaterSurface(Hit.GetComponent(), Hit.ImpactPoint);
		UWaterHitLibrary::SpawnWaterEffect(Weapon, Settings->BulletWaterEffect.LoadSynchronous(), SurfacePoint);
		if (USoundBase* Sound = Settings->BulletWaterSound.LoadSynchronous())
		{
			UGameplayStatics::PlaySoundAtLocation(Weapon, Sound, SurfacePoint);
		}
	}
}


void UWeaponComponentBase::BeginPlay()
{
	Super::BeginPlay();

	InitWeaponData();
}

void UWeaponComponentBase::InitWeaponData()
{
	if (IsValid(WeaponDataAsset) == false)
	{
		return;
	}

	WeaponDataRuntime = DuplicateObject<UWeaponDataAsset>(GetWeaponDataAsset(), this);
	SetCurrentAmmo(WeaponDataRuntime->MaxAmmo);
	SetCurrentMagazineAmmo(WeaponDataRuntime->MaxMagazineAmmo);
	HandleOnWeaponDataPropertyChanged();
	WeaponDataRuntime->OnWeaponDataPropertyChanged.AddDynamic(this, &ThisClass::HandleOnWeaponDataPropertyChanged);
}

void UWeaponComponentBase::StartFire_Implementation()
{
	if (bBurstPauseActive)
	{
		return;
	}

	// Hard stop for Burst weapons: once a barrage is under way, a re-press (double-click,
	// a held-then-re-pressed touch, etc.) must not restart it from shot 1 - only
	// bBurstPauseActive (the post-barrage reload gap) was guarded before, so a click landing
	// mid-burst would reset CurrentBurstCount and the BurstHandle timer, letting a barrage run
	// forever. FullAuto/SemiAuto weapons never set BurstHandle, so this is a no-op for them.
	if (UWorld* World = GetWorld())
	{
		if (World->GetTimerManager().IsTimerActive(BurstHandle))
		{
			return;
		}
	}

	if (!CanOwnerFireWeapon())
	{
		return;
	}

	// A blocked shot line starts nothing: no OnFireStarted, no burst, no cooldown (enemy-fire-line-of-sight REQ-4).
	if (IsOwnerShotLineBlocked())
	{
		return;
	}

	if (IsValid(WeaponDataRuntime) == false)
	{
		return;
	}

	if (GetCurrentAmmo() <= 0 &&
		WeaponDataRuntime->bInfiniteAmmo == false)
	{
		return;
	}

	OnFireStarted.Broadcast();

	switch (WeaponDataRuntime->FiringMode)
	{
	case EFiringMode::SemiAuto:
		Fire();
		break;

	case EFiringMode::FullAuto:
		Fire();
		GetWorld()->GetTimerManager().SetTimer(FireLoopHandle, this, &ThisClass::Fire, WeaponDataRuntime->CooldownTime,
		                                       true);
		break;

	case EFiringMode::Burst:
		Fire();
		CurrentBurstCount = 1;
		GetWorld()->GetTimerManager().SetTimer(BurstHandle, this, &ThisClass::HandleBurstFire,
		                                       WeaponDataRuntime->CooldownTime, true);
		break;
	}
}

void UWeaponComponentBase::StopFire_Implementation()
{
	GetWorld()->GetTimerManager().ClearTimer(FireLoopHandle);
	GetWorld()->GetTimerManager().ClearTimer(BurstHandle);
	OnFireStopped.Broadcast();
}

float UWeaponComponentBase::GetFireCooldownRemaining() const
{
	const UWorld* World = GetWorld();
	if (LastFireWorldTime < 0.0 || World == nullptr || !IsValid(WeaponDataRuntime) || WeaponDataRuntime->FiringMode == EFiringMode::Burst)
	{
		return 0.0f;
	}
	return FMath::Max(0.0f, static_cast<float>(LastFireWorldTime + WeaponDataRuntime->CooldownTime - World->GetTimeSeconds()));
}

void UWeaponComponentBase::Fire()
{
	WEAPON_COST_SCOPE(*this);
	if (!CanOwnerFireWeapon())
	{
		return;
	}

	if (GetCurrentAmmo() <= 0 &&
		WeaponDataRuntime->bInfiniteAmmo == false)
	{
		StopFire();
		return;
	}

	// Blocked line: skip the shot, spend nothing; a FullAuto loop retries on its next tick (REQ-4).
	if (IsOwnerShotLineBlocked())
	{
		return;
	}

	LastFireWorldTime = GetWorld()->GetTimeSeconds();
	switch (WeaponDataRuntime->FireType)
	{
	case EFireType::Projectile:
		FireProjectile();
		break;

	case EFireType::Hitscan:
		FireHitscan();
		break;

	case EFireType::Beam:
		FireBeam();
		break;

	default:
		break;
	}
}

namespace
{
	// Dev testing only: forces every weapon's inter-burst pause to 0 so barrage cycles can be
	// tested back-to-back without waiting out BurstPauseDuration. Shot spacing (CooldownTime) is
	// untouched. Affects enemy weapons too if any have a burst pause configured - acceptable for a
	// dev-only toggle, see specs/done-rocket-reload-system plan.md Risks.
	static TAutoConsoleVariable<bool> CVarIgnoreReloadTime(
		TEXT("heli.IgnoreReloadTime"),
		false,
		TEXT("Dev testing: if true, BurstPauseDuration is treated as 0 for all weapons."),
		ECVF_Default);
}

void UWeaponComponentBase::HandleBurstFire()
{
	// A disabled weapon (the helicopter crash) ends its barrage: no burnt shots, no reload pause, and a revive starts
	// a fresh one (code audit REQ-32).
	if (!bCanFire)
	{
		if (UWorld* World = GetWorld())
		{
			World->GetTimerManager().ClearTimer(BurstHandle);
		}
		CurrentBurstCount = 0;
		return;
	}

	// A blocked line holds the burst where it is: BurstHandle keeps ticking and the burst picks up on the next tick
	// with a clear line, without burning burst shots (enemy-fire-line-of-sight REQ-4).
	if (CanOwnerFireWeapon() && IsOwnerShotLineBlocked())
	{
		return;
	}

	++CurrentBurstCount;
	Fire();

	// Detect completion the instant the last shot of the barrage is fired, rather than on a
	// follow-up "overshoot" tick (CurrentBurstCount > BurstCount). The old overshoot check relied
	// on BurstHandle ticking one extra time after the last shot to notice the barrage was done,
	// which only happens automatically while the button is held continuously. On a release/re-press
	// cadence (UPlayerRocketLauncherComponent's resume path, REQ-12), the caller has no reason to
	// re-arm BurstHandle once CurrentBurstCount reaches BurstCount, so that extra tick never
	// happened, completion was never detected, bBurstPauseActive never got set, and the next press
	// fell through to a fresh Burst-mode StartFire that silently reset CurrentBurstCount = 1 -
	// letting the player keep clicking indefinitely without ever hitting a reload.
	if (CurrentBurstCount >= WeaponDataRuntime->BurstCount)
	{
		GetWorld()->GetTimerManager().ClearTimer(BurstHandle);

		// Marks "no barrage in progress" so a later StartFire_Implementation() (base or
		// UPlayerRocketLauncherComponent's override) treats the next press as a fresh
		// barrage rather than a resume - see specs/done-rocket-reload-system REQ-12.
		// Harmless for every existing caller: a fresh Burst-mode StartFire already
		// unconditionally sets CurrentBurstCount = 1, and nothing else reads this value
		// while a burst isn't actively firing.
		CurrentBurstCount = 0;

		const float EffectiveBurstPauseDuration = CVarIgnoreReloadTime.GetValueOnGameThread()
			? 0.f
			: (IsValid(WeaponDataRuntime) ? WeaponDataRuntime->BurstPauseDuration : 0.f);

		if (EffectiveBurstPauseDuration > 0.f)
		{
			bBurstPauseActive = true;
			// Lets an AI/component owner know this burst is done and a pause has started, so it can
			// decide whether to call StartFire() again once BurstPauseDuration elapses. The component
			// itself never loops bursts on its own - see specs/done-soldier-burst-fire-tuning REQ-5.
			OnFireStopped.Broadcast();
			GetWorld()->GetTimerManager().SetTimer(BurstPauseHandle, this, &ThisClass::HandleBurstPauseFinished,
			                                       EffectiveBurstPauseDuration, false);
		}
	}
}

void UWeaponComponentBase::HandleBurstPauseFinished()
{
	bBurstPauseActive = false;
}

void UWeaponComponentBase::CancelBurstPause()
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(BurstPauseHandle);
	}
	bBurstPauseActive = false;
}

void UWeaponComponentBase::CancelReload()
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(ReloadHandle);
	}
	bIsReloading = false;
}

float UWeaponComponentBase::GetBurstPauseDuration() const
{
	return IsValid(WeaponDataRuntime) ? WeaponDataRuntime->BurstPauseDuration : 0.f;
}

float UWeaponComponentBase::GetBurstPauseRemaining() const
{
	if (!bBurstPauseActive)
	{
		return 0.f;
	}

	UWorld* const World = GetWorld();
	return IsValid(World) ? World->GetTimerManager().GetTimerRemaining(BurstPauseHandle) : 0.f;
}

FVector UWeaponComponentBase::ApplyProjectileSpread(const FVector& BaseDirection) const
{
	if (!IsValid(WeaponDataRuntime) || WeaponDataRuntime->ProjectileSpread <= 0.f)
	{
		return BaseDirection;
	}

	const float SpreadDegrees = WeaponDataRuntime->ProjectileSpread
		+ (CurrentBurstCount - 1) * WeaponDataRuntime->ProjectileSpreadBloomPerShot;
	return FMath::VRandCone(BaseDirection, FMath::DegreesToRadians(SpreadDegrees));
}

void UWeaponComponentBase::FireProjectile()
{
	UWorld* World = GetWorld();
	if (IsValid(World) == false)
	{
		return;
	}

	if (IsValid(WeaponDataRuntime) == false)
	{
		return;
	}

	if (WeaponDataRuntime->FireType != EFireType::Projectile)
	{
		return;
	}

	if (ProjectileClass == nullptr)
	{
		return;
	}

	AActor* Owner = GetOwner();
	if (IsValid(Owner) == false)
	{
		return;
	}

	ArrayUtils::CleanArray(Projectiles);

	FTransform MuzzleTransform = GetShotMuzzleTransform();
	FVector BaseShotDirection = MuzzleTransform.GetRotation().Vector();

	FActorSpawnParameters SpawnParams;
	SpawnParams.Owner = Owner;
	SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	for (int32 i = 0; i < WeaponDataRuntime->AmmoPerShot; ++i)
	{
		FVector ShotDirection = ApplyProjectileSpread(BaseShotDirection);
		FVector SpawnLocation = MuzzleTransform.GetLocation() + ShotDirection * 100.0f;
		AdjustProjectileSpawnTransform(SpawnLocation, ShotDirection);
		const FRotator SpawnRotation = ShotDirection.Rotation();

		AProjectileBase* Projectile = World->SpawnActor<AProjectileBase>(
			ProjectileClass,
			SpawnLocation,
			SpawnRotation,
			SpawnParams
		);

		if (!IsValid(Projectile))
		{
			continue;
		}

		SetupSpawnedProjectile(Projectile);

		Projectiles.Add(Projectile);
	}

	ConsumeAmmo(WeaponDataRuntime->AmmoPerShot);

	SpawnShotFX(MuzzleTransform);
	PlayFireSound(MuzzleTransform.GetLocation());
	BroadcastWeaponShotFired(MuzzleTransform);
}

void UWeaponComponentBase::FireHitscan()
{
	UWorld* World = GetWorld();
	if (!World) return;

	FTransform MuzzleTransform = GetShotMuzzleTransform();
	FVector Start = MuzzleTransform.GetLocation();
	FVector ShotDirection = MuzzleTransform.GetRotation().Vector();
	FVector End = Start + (ShotDirection * WeaponDataRuntime->HitscanRange);

	// Apply spread
	float SpreadAngleRad = FMath::DegreesToRadians(WeaponDataRuntime->HitscanSpread);
	ShotDirection = FMath::VRandCone(ShotDirection, SpreadAngleRad);
	End = Start + (ShotDirection * WeaponDataRuntime->HitscanRange);

	FHitResult Hit;
	FCollisionQueryParams Params;
	Params.AddIgnoredActor(GetOwner());

	SpawnShotFX(MuzzleTransform);
	PlayFireSound(MuzzleTransform.GetLocation());

	ConsumeAmmo(WeaponDataRuntime->AmmoPerShot);

	if (World->LineTraceSingleByChannel(Hit, Start, End, ECC_Visibility, Params))
	{
		BroadcastWeaponHitscanHit(Hit);
		HandleProjectileCollisionHit(Hit);
	}
	else
	{
		BroadcastWeaponHitscanMiss(Start, End);
	}

	BroadcastWeaponShotFired(MuzzleTransform);
}

bool UWeaponComponentBase::HandleProjectileCollisionHit(const FHitResult& Hit)
{
	AActor* HitActor = Hit.GetActor();
	if (IsValid(HitActor) == false)
	{
		return false;
	}

	if (!IsValid(WeaponDataRuntime))
	{
		return false;
	}

	const FProjectileCollisionRuleEvaluation Evaluation =
		UProjectileCollisionRuleUtils::EvaluateProjectileCollisionRules(
			WeaponDataRuntime->ProjectileCollisionRuleConfig,
			HitActor);

	if (Evaluation.Result == EProjectileCollisionRuleResult::NotProjectile)
	{
		FVector ShotDirection = (Hit.TraceEnd - Hit.TraceStart).GetSafeNormal();
		if (ShotDirection.IsNearlyZero())
		{
			ShotDirection = GetMuzzleTransform().GetRotation().Vector();
		}

		ApplyDamage(
			HitActor,
			ShotDirection,
			Hit,
			GetOwner() != nullptr ? GetOwner()->GetInstigatorController() : nullptr,
			GetOwner(),
			nullptr
		);

		if (UWaterHitLibrary::IsWaterHit(Hit))
		{
			SpawnHitscanWaterPuff(this, Hit);
		}
		else if (!UWeaponSystemHitSettings::TrySpawnPlayerHit(this, Hit))
		{
			SpawnFXAtLocation(WeaponDataRuntime->FXData.ImpactFX, Hit.Location,
			                  Hit.ImpactNormal.Rotation().GetInverse(), FVector(WeaponDataRuntime->FXData.ImpactFXScale));
		}

		return true;
	}

	switch (Evaluation.Result)
	{
	case EProjectileCollisionRuleResult::RulesDisabled:
	case EProjectileCollisionRuleResult::IgnoredByRules:
		return true;

	case EProjectileCollisionRuleResult::DestroyProjectile:
		if (AProjectileBase* HitProjectile = Evaluation.HitProjectile.Get())
		{
			HitProjectile->ExplodeProjectile(Hit);
		}
		break;
	default:
		break;
	}

	return true;
}

bool UWeaponComponentBase::CanOwnerFireWeapon() const
{
	// Audit 2026-11-28 G10-2: a reload blocks firing through bIsReloading, so it can't re-enable a weapon its owner
	// disabled with SetCanFire(false) (the helicopter crash) when it finishes.
	if (bCanFire == false || bIsReloading)
	{
		return false;
	}

	AActor* Owner = GetOwner();
	if (!IsValid(Owner) || !Owner->GetClass()->ImplementsInterface(UWeaponUserInterface::StaticClass()))
	{
		return false;
	}

	return IWeaponUserInterface::Execute_CanFireWeapon(Owner, const_cast<UWeaponComponentBase*>(this));
}

bool UWeaponComponentBase::IsOwnerShotLineBlocked() const
{
	const IWeaponUserInterface* WeaponUser = Cast<IWeaponUserInterface>(GetOwner());
	return WeaponUser != nullptr && WeaponUser->IsShotLineBlocked(this);
}

FTransform UWeaponComponentBase::GetShotMuzzleTransform() const
{
	if (IsValid(WeaponDataRuntime) == false)
	{
		return FTransform::Identity;
	}

	AActor* Owner = GetOwner();
	if (IsValid(Owner) == false)
	{
		return FTransform::Identity;
	}

	const FName MuzzleSocketName = WeaponDataRuntime->MuzzleSocketName;
	if (Owner->GetClass()->ImplementsInterface(UWeaponUserInterface::StaticClass()))
	{
		const FTransform OwnerResolvedMuzzleTransform = IWeaponUserInterface::Execute_GetMuzzleTransform(
			Owner,
			const_cast<UWeaponComponentBase*>(this),
			MuzzleSocketName,
			EWeaponMuzzleTransformUsage::Shot);
		if (!OwnerResolvedMuzzleTransform.Equals(FTransform::Identity))
		{
			return OwnerResolvedMuzzleTransform;
		}
	}

	return GetMuzzleTransform();
}

FVector UWeaponComponentBase::GetShotMuzzleLocation() const
{
	AActor* Owner = GetOwner();
	if (IsValid(WeaponDataRuntime) && IsValid(Owner) && Owner->GetClass()->ImplementsInterface(UWeaponUserInterface::StaticClass()))
	{
		const FTransform OwnerResolvedMuzzleTransform = IWeaponUserInterface::Execute_GetMuzzleTransform(
			Owner,
			const_cast<UWeaponComponentBase*>(this),
			WeaponDataRuntime->MuzzleSocketName,
			EWeaponMuzzleTransformUsage::Preview);
		if (!OwnerResolvedMuzzleTransform.Equals(FTransform::Identity))
		{
			return OwnerResolvedMuzzleTransform.GetLocation();
		}
	}
	return GetMuzzleTransform().GetLocation();
}

void UWeaponComponentBase::FireBeam()
{
	if (WeaponDataRuntime->FireType != EFireType::Beam)
	{
		return;
	}

	ConsumeAmmo(WeaponDataRuntime->AmmoPerShot);

	BroadcastWeaponShotFired(GetShotMuzzleTransform());

	// Spawn a beam FX from muzzle
	// Optionally attach a timer to apply DoT every X seconds
	if (WeaponDataRuntime->DamageData.DamagePerTick > 0)
	{
		// Start a timer to apply WeaponData->DamagePerTick over WeaponData->BeamDuration
	}
}

void UWeaponComponentBase::BroadcastWeaponShotFired(const FTransform& MuzzleTransform)
{
	OnShotFired.Broadcast(MuzzleTransform);
}

void UWeaponComponentBase::BroadcastWeaponHitscanHit(const FHitResult& Hit)
{
	OnHitscanHit.Broadcast(Hit);
}

void UWeaponComponentBase::BroadcastWeaponHitscanMiss(const FVector& TraceStart, const FVector& TraceEnd)
{
	OnHitscanMiss.Broadcast(TraceStart, TraceEnd);
}

void UWeaponComponentBase::HandleOnWeaponDataPropertyChanged()
{
	SetProjectileClass(GetProjectileClassByType(WeaponDataRuntime->ProjectileType));
}

// Audit 2026-11-28 G10-2: no recursion and no lock-up with ReloadTime <= 0 or MaxMagazineAmmo <= 0. A reload only starts
// when there is something to load, never while one runs, and OnReloadFinished sets the magazine directly.
void UWeaponComponentBase::Reload()
{
	if (bIsReloading || !IsValid(WeaponDataRuntime))
	{
		return;
	}
	if (WeaponDataRuntime->MaxMagazineAmmo <= 0 || GetCurrentAmmo() <= 0)
	{
		// Nothing to load: the weapon stays empty (the CurrentAmmo gate stops it firing).
		return;
	}

	const float InRate = WeaponDataRuntime->ReloadData.ReloadTime;
	UWorld* const World = GetWorld();
	if (InRate > 0.f && IsValid(World))
	{
		bIsReloading = true;
		World->GetTimerManager().SetTimer(ReloadHandle, this, &ThisClass::OnReloadFinished, InRate, false);
	}
	else
	{
		OnReloadFinished();
	}
}

void UWeaponComponentBase::OnReloadFinished()
{
	bIsReloading = false;
	if (!IsValid(WeaponDataRuntime))
	{
		return;
	}
	// G10-3: the magazine comes out of CurrentAmmo, which already counts every round left.
	CurrentMagazineAmmo = FMath::Clamp(GetCurrentAmmo(), 0, FMath::Max(0, WeaponDataRuntime->MaxMagazineAmmo));
}

void UWeaponComponentBase::ConsumeAmmo(int32 Amount)
{
	if (!IsValid(WeaponDataRuntime) || WeaponDataRuntime->bInfiniteAmmo || Amount <= 0)
	{
		return;
	}
	CurrentAmmo = FMath::Max(0, CurrentAmmo - Amount);
	CurrentMagazineAmmo = FMath::Clamp(CurrentMagazineAmmo - Amount, 0, CurrentAmmo);
	if (CurrentMagazineAmmo == 0)
	{
		Reload();
	}
}

void UWeaponComponentBase::ApplyDamage_Implementation(AActor* DamagedActor, FVector const& HitFromDirection,
                                                      FHitResult const& HitInfo, AController* EventInstigator,
                                                      AActor* DamageCauser, TSubclassOf<UDamageType> DamageTypeClass)
{
	if (WeaponDataRuntime->FireType == EFireType::Hitscan)
	{
		UGameplayStatics::ApplyPointDamage(
			DamagedActor,
			WeaponDataRuntime->DamageData.BaseDamage,
			HitFromDirection,
			HitInfo,
			EventInstigator,
			DamageCauser,
			DamageTypeClass
		);
	}
}

void UWeaponComponentBase::SetCurrentAmmo(const int32 NewCurrentAmmo)
{
	// G10-3: never negative. An empty magazine with no reload running (it ran dry with nothing left to load) refills
	// at once when ammo comes back (soldier/commander refills); a magazine never holds more than CurrentAmmo.
	CurrentAmmo = FMath::Max(0, NewCurrentAmmo);
	if (IsValid(WeaponDataRuntime) && !WeaponDataRuntime->bInfiniteAmmo)
	{
		if (CurrentMagazineAmmo == 0 && !bIsReloading)
		{
			CurrentMagazineAmmo = FMath::Clamp(CurrentAmmo, 0, FMath::Max(0, WeaponDataRuntime->MaxMagazineAmmo));
		}
		CurrentMagazineAmmo = FMath::Min(CurrentMagazineAmmo, CurrentAmmo);
	}
}

void UWeaponComponentBase::SetCurrentMagazineAmmo(const int32 NewCurrentMagazineAmmo)
{
	if (NewCurrentMagazineAmmo <= 0)
	{
		CurrentMagazineAmmo = 0;
		Reload();
		return;
	}

	if (CurrentMagazineAmmo != NewCurrentMagazineAmmo)
	{
		CurrentMagazineAmmo = NewCurrentMagazineAmmo;
	}
}

TSubclassOf<AProjectileBase> UWeaponComponentBase::GetProjectileClassByType(const EProjectileType& ProjectileType) const
{
	if (ProjectileClasses.Contains(ProjectileType))
	{
		return *ProjectileClasses.Find(ProjectileType);
	}

	// No mapping: return an empty class so FireProjectile does not fire the abstract base into a failed spawn (G10-4).
	UE_LOG(LogTemp, Warning, TEXT("%s: no ProjectileClasses entry for projectile type %d"), *GetNameSafe(this), static_cast<int32>(ProjectileType));
	return nullptr;
}

void UWeaponComponentBase::SetProjectileClass(TSubclassOf<AProjectileBase> NewProjectileClass)
{
	if (ProjectileClass == NewProjectileClass)
	{
		return;
	}

	ProjectileClass = NewProjectileClass;
	OnProjectileClassChanged.Broadcast(NewProjectileClass);
}

UNiagaraComponent* UWeaponComponentBase::SpawnFXAtLocation_Implementation(
	UNiagaraSystem* SystemTemplate, FVector Location, FRotator Rotation, FVector Scale, bool bAutoDestroy,
	bool bShouldAutoActivate)
{
	AActor* OwnerActor = GetOwner();
	return UNiagaraFunctionLibrary::SpawnSystemAtLocation(OwnerActor, SystemTemplate, Location, Rotation, Scale,
	                                                      bAutoDestroy, bShouldAutoActivate);
}

void UWeaponComponentBase::SpawnShotFX(const FTransform& MuzzleTransform)
{
	if (!WeaponDataRuntime)
	{
		return;
	}
	const FFXData& FX = WeaponDataRuntime->FXData;
	const FVector Location = MuzzleTransform.GetLocation();
	const FRotator Rotation = MuzzleTransform.Rotator();
	if (FX.MuzzleFlashFX != nullptr)
	{
		SpawnFXAtLocation(FX.MuzzleFlashFX, Location, Rotation, FVector(FX.MuzzleFlashFXScale));
	}
	if (FX.ShellEjectFX != nullptr)
	{
		SpawnFXAtLocation(FX.ShellEjectFX, Location, Rotation, FVector(FX.ShellEjectFXScale));
	}
}

TFunction<float(const AActor* Owner, const FVector& Location)> UWeaponComponentBase::SoundVolumeScaleProvider;

#if WITH_DEV_AUTOMATION_TESTS
TFunction<void(const UWeaponComponentBase*, const USoundBase*, float)> UWeaponComponentBase::SoundPlayedTestHook;
#endif

void UWeaponComponentBase::PlayFireSound(const FVector& Location)
{
	if (IsValid(WeaponDataRuntime) && IsValid(WeaponDataRuntime->FXData.FireSound))
	{
		PlaySoundAtLocation(WeaponDataRuntime->FXData.FireSound, Location,
		                    WeaponDataRuntime->FXData.FireSoundVolumeMultiplier);
	}
}

void UWeaponComponentBase::PlaySoundAtLocation_Implementation(USoundBase* Sound, FVector Location,
                                                              float VolumeMultiplier, float PitchMultiplier,
                                                              float StartTime)
{
#if WITH_DEV_AUTOMATION_TESTS
	if (SoundPlayedTestHook)
	{
		SoundPlayedTestHook(this, Sound, VolumeMultiplier);
	}
#endif

	AActor* OwnerActor = GetOwner();
	if (SoundVolumeScaleProvider)
	{
		VolumeMultiplier *= SoundVolumeScaleProvider(OwnerActor, Location);
	}
	UGameplayStatics::PlaySoundAtLocation(OwnerActor, Sound, Location, VolumeMultiplier, PitchMultiplier, StartTime);
}

AActor* UWeaponComponentBase::GetNearestTarget_Implementation()
{
	return nullptr;
}

void UWeaponComponentBase::SetupSpawnedProjectile(AProjectileBase* SpawnedProjectile)
{
	AActor* Owner = GetOwner();
	if (IsValid(Owner) == false)
	{
		return;
	}

	if (IsValid(SpawnedProjectile))
	{
		if (IsValid(WeaponDataRuntime))
		{
			SpawnedProjectile->ShieldSuppressionTime = WeaponDataRuntime->ShieldSuppressionTime;
		}
		if (IsValid(WeaponDataRuntime) && IsValid(SpawnedProjectile->MeshComponent))
		{
			SpawnedProjectile->Config.Damage = WeaponDataRuntime->DamageData.BaseDamage;

			if (UProjectileMovementComponent* Movement = SpawnedProjectile->FindComponentByClass<UProjectileMovementComponent>())
			{
				Movement->Velocity = SpawnedProjectile->GetActorForwardVector() * WeaponDataRuntime->ProjectileSpeed;
			}
		}

		const float ProjectileLifeSpan = WeaponDataRuntime ? WeaponDataRuntime->ProjectileLifeSpan : FallbackProjectileLifeSpan;
		SpawnedProjectile->SetOwner(Owner);
		SpawnedProjectile->SetInstigator(Owner->GetInstigator());

		TArray<AActor*> IgnoredActors;
		IgnoredActors.Add(Owner);
		Owner->GetAttachedActors(IgnoredActors, false, true);

		// A weapon on a child actor (e.g. a soldier standing in a nest) also ignores the parent actor and its
		// attachments, so the shot doesn't hit the cover it's fired from.
		if (AActor* const ParentActor = Owner->GetParentActor())
		{
			IgnoredActors.AddUnique(ParentActor);
			ParentActor->GetAttachedActors(IgnoredActors, false, true);
		}

		if (IsValid(SpawnedProjectile->MeshComponent))
		{
			for (AActor* IgnoredActor : IgnoredActors)
			{
				if (!IsValid(IgnoredActor))
				{
					continue;
				}

				SpawnedProjectile->MeshComponent->IgnoreActorWhenMoving(IgnoredActor, true);
			}
		}

		SpawnedProjectile->SetLifeSpan(ProjectileLifeSpan);

		// Config first, so OnProjectileSetupFinished listeners see the final collision rules; runtime data may be null (G10-5).
		if (IsValid(WeaponDataRuntime))
		{
			SpawnedProjectile->Config.CollisionRuleConfig = WeaponDataRuntime->ProjectileCollisionRuleConfig;
		}

		SpawnedProjectile->OnProjectileSetupFinished.Broadcast();

		// TODO: Make Interface call to owner of the component to get it`s tag and set ProjectileFaction
		// SpawnedProjectile->Config.CollisionRuleConfig.ProjectileFactionTag = ModularWeaponSystem::None;
	}
}

FTransform UWeaponComponentBase::GetMuzzleTransform_Implementation() const
{
	if (IsValid(WeaponDataRuntime) == false)
	{
		return FTransform::Identity;
	}

	AActor* Owner = GetOwner();
	if (IsValid(Owner) == false)
	{
		return FTransform::Identity;
	}

	const FName MuzzleSocketName = IsValid(WeaponDataRuntime)
		                              ? WeaponDataRuntime->MuzzleSocketName
		                              : NAME_None;

	if (Owner->GetClass()->ImplementsInterface(UWeaponUserInterface::StaticClass()))
	{
		const FTransform OwnerResolvedMuzzleTransform = IWeaponUserInterface::Execute_GetMuzzleTransform(
			Owner,
			const_cast<UWeaponComponentBase*>(this),
			MuzzleSocketName,
			EWeaponMuzzleTransformUsage::Preview);
		if (!OwnerResolvedMuzzleTransform.Equals(FTransform::Identity))
		{
			return OwnerResolvedMuzzleTransform;
		}
	}

	if (USkeletalMeshComponent* SkeletalMesh = Owner->FindComponentByClass<USkeletalMeshComponent>())
	{
		return SkeletalMesh->GetSocketTransform(MuzzleSocketName);
	}
	else if (UStaticMeshComponent* StaticMesh = Owner->FindComponentByClass<UStaticMeshComponent>())
	{
		return StaticMesh->GetSocketTransform(MuzzleSocketName);
	}
	else if (USceneComponent* SceneComponent = Owner->FindComponentByClass<USceneComponent>())
	{
		return SceneComponent->GetSocketTransform(MuzzleSocketName);
	}

	return FTransform::Identity;
}

void UWeaponComponentBase::SetBaseDamage(float NewBaseDamage)
{
	if (IsValid(WeaponDataRuntime))
	{
		WeaponDataRuntime->DamageData.BaseDamage = NewBaseDamage;
	}
}
