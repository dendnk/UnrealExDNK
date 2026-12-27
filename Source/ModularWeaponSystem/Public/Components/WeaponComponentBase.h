// Copyright 2025 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#pragma once

#include "UI/UserWidgetSpawnerComponent.h"
#include "Data/WeaponDataAsset.h"
#include "WeaponComponentBase.generated.h"

class AProjectileBase;
class UNiagaraSystem;
class USoundBase;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnProjectileClassChangedDelegate, TSubclassOf<AProjectileBase>, NewProjectileClass);
DECLARE_DYNAMIC_MULTICAST_DELEGATE(FOnWeaponFireStateChangedDelegate);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnWeaponShotFiredDelegate, FTransform, MuzzleTransform);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FOnWeaponHitscanHitDelegate, const FHitResult&, HitResult);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FOnWeaponHitscanMissDelegate, FVector, TraceStart, FVector, TraceEnd);


/**
 * Base Weapon Component Class
 */
UCLASS(Abstract, Blueprintable, ClassGroup = (Weapons), meta = (BlueprintSpawnableComponent))
class MODULARWEAPONSYSTEM_API UWeaponComponentBase : public UUserWidgetSpawnerComponent
{
    GENERATED_BODY()

protected:
    virtual void BeginPlay() override;

    virtual void InitWeaponData();
    virtual void Fire();
    virtual void FireProjectile();
    virtual void FireHitscan();
    virtual void FireBeam();

    // Hook for subclasses to constrain the projectile's spawn location/direction (e.g. a
    // fixed-lane game where the muzzle socket can sit off the play plane) before the
    // projectile actor is spawned in FireProjectile(). No-op by default.
    virtual void AdjustProjectileSpawnTransform(FVector& InOutSpawnLocation, FVector& InOutShotDirection) const {}
    virtual bool HandleProjectileCollisionHit(const FHitResult& Hit);
    bool CanOwnerFireWeapon() const;
    // The owner's IWeaponUserInterface::IsShotLineBlocked (false without the interface).
    bool IsOwnerShotLineBlocked() const;
    virtual FTransform GetShotMuzzleTransform() const;
    void BroadcastWeaponShotFired(const FTransform& MuzzleTransform);
    void BroadcastWeaponHitscanHit(const FHitResult& Hit);
    void BroadcastWeaponHitscanMiss(const FVector& TraceStart, const FVector& TraceEnd);

public:
    virtual void HandleBurstFire();
    virtual void SetupSpawnedProjectile(AProjectileBase* SpawnedProjectile);

    UFUNCTION()
    void HandleOnWeaponDataPropertyChanged();

    void Reload();

    void OnReloadFinished();

    // Audit 2026-11-28 G10-3: CurrentAmmo is the one ammo counter. Every gate (StartFire/Fire, launchers, bullet time)
    // reads it and every shot takes from it here, whatever the fire type; it never goes below 0. The magazine only
    // counts the shots left before the next reload pause (never more than CurrentAmmo). No-op for infinite ammo.
    void ConsumeAmmo(int32 Amount);

public:
    UFUNCTION(BlueprintCallable, BlueprintNativeEvent, Category = "Weapon|Fire")
    void StartFire();

    UFUNCTION(BlueprintCallable, BlueprintNativeEvent, Category = "Weapon|Fire")
    void StopFire();

    UFUNCTION(BlueprintCallable, BlueprintNativeEvent, Category = "Weapon|Fire")
    void ApplyDamage(AActor* DamagedActor, FVector const& HitFromDirection, FHitResult const& HitInfo, AController* EventInstigator, AActor* DamageCauser, TSubclassOf<UDamageType> DamageTypeClass);

    UFUNCTION(BlueprintCallable, Category = "Setters")
    void SetCanFire(bool bNewCanFire) { bCanFire = bNewCanFire; }

    UFUNCTION(BlueprintCallable, Category = "Getters")
    bool GetCanFire() const { return bCanFire; }

    UFUNCTION(BlueprintPure, Category = "Weapon|Data")
    UWeaponDataAsset* GetWeaponDataAsset() const { return WeaponDataAsset; };

    // Where the next shot leaves from, for owners that check the shot line. Asks the owner with Usage Preview, so it
    // doesn't advance a muzzle-socket cycle or re-roll aim error the way a Shot query does.
    FVector GetShotMuzzleLocation() const;

    UFUNCTION(BlueprintPure, Category = "Weapon|Data")
    UWeaponDataAsset* GetWeaponDataRuntime() const { return WeaponDataRuntime; };

    UFUNCTION(BlueprintPure, Category = "Weapon|Data")
    int32 GetCurrentAmmo() const { return CurrentAmmo; };

    UFUNCTION(BlueprintCallable, Category = "Weapon|Data")
    void SetCurrentAmmo(const int32 NewCurrentAmmo);

    UFUNCTION(BlueprintPure, Category = "Weapon|Data")
    int32 GetCurrentMagazineAmmo() const { return CurrentMagazineAmmo; };

    UFUNCTION(BlueprintCallable, Category = "Weapon|Data")
    void SetCurrentMagazineAmmo(const int32 NewCurrentMagazineAmmo);

    // Reload-progress state for UI (e.g. a shade/countdown on the fire button), driven by the
    // inter-burst pause (BurstPauseDuration), not the separate Reload()/bIsReloading system.
    UFUNCTION(BlueprintPure, Category = "Weapon|Fire")
    bool IsBurstPauseActive() const { return bBurstPauseActive; }

    // Ends a running post-burst pause now, so the next StartFire() starts a fresh burst. Leaves a burst that is still
    // firing alone. Used by AI owners that override their own fire rhythm (HeliAce commander volleys).
    void CancelBurstPause();

    // Ends a running magazine reload without loading; a following SetCurrentAmmo fills the empty magazine. Same users
    // as CancelBurstPause.
    void CancelReload();

    UFUNCTION(BlueprintPure, Category = "Weapon|Fire")
    float GetBurstPauseDuration() const;

    UFUNCTION(BlueprintPure, Category = "Weapon|Fire")
    float GetBurstPauseRemaining() const;

    // Seconds until CooldownTime has passed since the last shot (FullAuto and SemiAuto; 0 for Burst, which has its pause).
    // StartFire doesn't check it: an AI owner that stops and restarts its fire asks here, so a restart can't skip the
    // cooldown.
    float GetFireCooldownRemaining() const;

    UFUNCTION(BlueprintCallable, BlueprintNativeEvent, Category = "Weapon|Data")
    FTransform GetMuzzleTransform() const;

    UFUNCTION(BlueprintCallable, Category = "Weapon|Data")
    void SetBaseDamage(float NewBaseDamage);


    UFUNCTION(BlueprintCallable, Category = "Weapon|Projectile")
    TSubclassOf<AProjectileBase> GetProjectileClassByType(const EProjectileType& ProjectileType) const;

    UFUNCTION(BlueprintCallable, Category = "Weapon|Projectile")
    void SetProjectileClass(TSubclassOf<AProjectileBase> NewProjectileClass);

    UFUNCTION(BlueprintCallable, Category = "Weapon|Projectile")
    TSubclassOf<AProjectileBase> GetProjectileClass() const { return ProjectileClass; };

    UPROPERTY(BlueprintAssignable, Category = "Weapon|Projectile")
    FOnProjectileClassChangedDelegate OnProjectileClassChanged;

    UPROPERTY(BlueprintAssignable, Category = "Weapon|Fire")
    FOnWeaponFireStateChangedDelegate OnFireStarted;

    UPROPERTY(BlueprintAssignable, Category = "Weapon|Fire")
    FOnWeaponFireStateChangedDelegate OnFireStopped;

    UPROPERTY(BlueprintAssignable, Category = "Weapon|Fire")
    FOnWeaponShotFiredDelegate OnShotFired;

    UPROPERTY(BlueprintAssignable, Category = "Weapon|Hitscan")
    FOnWeaponHitscanHitDelegate OnHitscanHit;

    UPROPERTY(BlueprintAssignable, Category = "Weapon|Hitscan")
    FOnWeaponHitscanMissDelegate OnHitscanMiss;

    UFUNCTION(BlueprintCallable, BlueprintNativeEvent, Category = "Weapon|Targets")
    AActor* GetNearestTarget();

    UFUNCTION(BlueprintNativeEvent, Category = "Weapon|FX")
    UNiagaraComponent* SpawnFXAtLocation(UNiagaraSystem* SystemTemplate, FVector Location, FRotator Rotation = FRotator::ZeroRotator, FVector Scale = FVector(1.f), bool bAutoDestroy = true, bool bShouldAutoActivate = true);

    /** Per-shot FX at the muzzle: FXData.MuzzleFlashFX and FXData.ShellEjectFX, oriented along the barrel. */
    void SpawnShotFX(const FTransform& MuzzleTransform);

    UFUNCTION(BlueprintNativeEvent, Category = "Weapon|FX")
    void PlaySoundAtLocation(USoundBase* Sound, FVector Location, float VolumeMultiplier = 1.f, float PitchMultiplier = 1.f, float StartTime = 0.f);

    // Every shot sound goes through here: FXData.FireSound at FXData.FireSoundVolumeMultiplier. Don't pass FireSound to
    // PlaySoundAtLocation directly, that skips the multiplier.
    void PlayFireSound(const FVector& Location);

#if WITH_DEV_AUTOMATION_TESTS
    // Tests only: told of every weapon sound with the volume it was asked for (before SoundVolumeScaleProvider).
    static TFunction<void(const UWeaponComponentBase* Weapon, const USoundBase* Sound, float Volume)> SoundPlayedTestHook;
#endif

    // Optional game-side hook: extra volume factor for a weapon sound played at Location by Owner (e.g. distance
    // falloff). Unbound by default (factor 1). Bound/cleared by the game instance; game thread only.
    static TFunction<float(const AActor* Owner, const FVector& Location)> SoundVolumeScaleProvider;

protected:
    UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Weapon|Data", meta = (AllowPrivateAccess))
    TObjectPtr<UWeaponDataAsset> WeaponDataAsset;

    UPROPERTY(Transient, BlueprintReadWrite, Category = "Weapon|Data", meta = (AllowPrivateAccess))
    TObjectPtr<UWeaponDataAsset> WeaponDataRuntime;

    UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category = "Weapon|Projectile", meta = (AllowPrivateAccess))
    TMap<EProjectileType, TSubclassOf<AProjectileBase>> ProjectileClasses;


    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Weapon|Fire")
    bool bIsReloading = false;

    FTimerHandle FireLoopHandle;
    FTimerHandle BurstHandle;
    FTimerHandle BurstPauseHandle;
    FTimerHandle ReloadHandle;
    int32 CurrentBurstCount = 0;
    bool bBurstPauseActive = false;
    // World time of the last shot; negative = none yet.
    double LastFireWorldTime = -1.0;

    UFUNCTION()
    virtual void HandleBurstPauseFinished();

    // Base spread direction helper shared by both FireProjectile() implementations
    // (UWeaponComponentBase's own and RocketLauncherComponent's full override).
    FVector ApplyProjectileSpread(const FVector& BaseDirection) const;

    UPROPERTY()
    int32 CurrentAmmo;

    UPROPERTY()
    int32 CurrentMagazineAmmo;

    UPROPERTY()
    TSubclassOf<AProjectileBase> ProjectileClass;

    UPROPERTY()
    TArray<TWeakObjectPtr<AProjectileBase>> Projectiles;

    static constexpr float FallbackProjectileLifeSpan = 15.f;

private:
    UPROPERTY(EditDefaultsOnly, Category = "Weapon|Fire")
    bool bCanFire = true;

};
