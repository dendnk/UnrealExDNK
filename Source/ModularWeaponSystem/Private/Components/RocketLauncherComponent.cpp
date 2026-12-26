// Copyright 2025 [UnrealExDNK | Modular Weapon System : Denis Kruchok]. All rights reserved.

#include "Components/RocketLauncherComponent.h"
#include "Diagnostics/WeaponCostScope.h"
#include "GameFramework/ProjectileMovementComponent.h"
#include "Projectiles/ProjectileBase.h"
#include "UnrealExDNKUtils.h"
#include "Components/SkinnedMeshComponent.h"
#include "Components/StaticMeshComponent.h"

namespace
{
	// Launch FX sits at the back of the rocket pod, where the motor fires, not at the muzzle (the pod's front end).
	// A mesh marks each pod's back with a "LaunchFX*" socket (e.g. LaunchFX_Rocket_L/_R); the one nearest the
	// muzzle wins, so it follows the side the owner picked. Without such a socket the FX stays at the muzzle.
	FTransform FindLaunchFXTransform(const AActor* Owner, const FTransform& MuzzleTransform)
	{
		static const FString Prefix = TEXT("LaunchFX");
		FTransform Best = MuzzleTransform;
		float BestDistSq = TNumericLimits<float>::Max();
		if (!IsValid(Owner))
		{
			return Best;
		}
		TInlineComponentArray<UMeshComponent*> Meshes(Owner);
		for (const UMeshComponent* Mesh : Meshes)
		{
			if (!IsValid(Mesh) || !Mesh->IsVisible())
			{
				continue;
			}
			for (const FName& Socket : Mesh->GetAllSocketNames())
			{
				if (!Socket.ToString().StartsWith(Prefix))
				{
					continue;
				}
				const FTransform SocketTransform = Mesh->GetSocketTransform(Socket);
				const float DistSq = FVector::DistSquared(SocketTransform.GetLocation(), MuzzleTransform.GetLocation());
				if (DistSq < BestDistSq)
				{
					BestDistSq = DistSq;
					// Turned 180 degrees about the muzzle's up axis: the motor's blast goes out the back of the pod.
					// Facing forward it only looked right in flight (the helicopter outran it) and shot forward at a hover.
					const FQuat BackBlast = MuzzleTransform.GetRotation() * FQuat(FVector::UpVector, PI);
					Best = FTransform(BackBlast, SocketTransform.GetLocation(), MuzzleTransform.GetScale3D());
				}
			}
		}
		return Best;
	}
}


URocketLauncherComponent::URocketLauncherComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
    PrimaryComponentTick.TickInterval = TickInterval;

    ResetCachedRocketBounds();
}

AActor* URocketLauncherComponent::GetNearestTarget_Implementation()
{
    return Super::GetNearestTarget_Implementation();
}

void URocketLauncherComponent::BeginPlay()
{
	Super::BeginPlay();
}

void URocketLauncherComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    ClearHomingRocketData();

    Super::EndPlay(EndPlayReason);
}

void URocketLauncherComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
    WEAPON_COST_SCOPE(*this);
    Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

    UpdateHomingRocketData();
}

void URocketLauncherComponent::FireProjectile()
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

	// HeliAce plays out on a fixed Y=0 lane, but the muzzle's aim yaw can drift off it
	// (camera look input, backward-flight 180 flip). Flatten the spawn direction and
	// location here, before the projectile is spawned/velocity is derived from its
	// forward vector in SetupSpawnedProjectile, so dumbfire rockets fly along Y=0
	// instead of drifting away from on-lane targets.
	FVector ShotDirection = ApplyProjectileSpread(MuzzleTransform.GetRotation().Vector());
	ShotDirection.Y = 0.0f;
	if (!ShotDirection.IsNearlyZero())
	{
		ShotDirection = ShotDirection.GetSafeNormal();
	}

	FVector SpawnLocation = MuzzleTransform.GetLocation() + ShotDirection * ProjectileSpawnForwardOffset;
	SpawnLocation.Y = 0.0f;

	const FRotator SpawnRotation = ShotDirection.Rotation();

	FActorSpawnParameters SpawnParams;
	SpawnParams.Owner = Owner;
	SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	for (int32 i = 0; i < WeaponDataRuntime->AmmoPerShot; ++i)
	{
		AProjectileBase* Projectile = World->SpawnActor<AProjectileBase>(
			ProjectileClass,
			SpawnLocation,
			SpawnRotation,
			SpawnParams
		);

		SetupSpawnedProjectile(Projectile);

		Projectiles.Add(Projectile);
	}

	ConsumeAmmo(WeaponDataRuntime->AmmoPerShot);

	SpawnShotFX(FindLaunchFXTransform(Owner, MuzzleTransform));
	PlayFireSound(MuzzleTransform.GetLocation());
}

void URocketLauncherComponent::SetupSpawnedProjectile(AProjectileBase* SpawnedProjectile)
{
    Super::SetupSpawnedProjectile(SpawnedProjectile);

    if (!IsValid(SpawnedProjectile))
    {
        return;
    }

    AActor* Target = GetNearestTarget();
    if (IsValid(Target))
    {
        // Generic hook: lets any projectile subclass react to its target (e.g. steer
        // towards it) without needing the built-in ProjectileMovementComponent homing below.
        SpawnedProjectile->SetProjectileTarget(Target);
    }

    if (IsValid(SpawnedProjectile->MeshComponent) &&
        GetWeaponDataRuntime()->ProjectileType == EProjectileType::HomingRocket)
    {
        if (UProjectileMovementComponent* Movement = SpawnedProjectile->FindComponentByClass<UProjectileMovementComponent>())
        {
            if (IsValid(Target))
            {
                Movement->HomingTargetComponent = Target->GetRootComponent();

                HomingTargets.Add({ SpawnedProjectile, Target });
            }
        }
    }
}

void URocketLauncherComponent::ResetCachedRocketBounds()
{
    CachedRocketBounds.Origin = FVector::ZeroVector;
    CachedRocketBounds.BoxExtent = FVector::ZeroVector;
    CachedRocketBounds.SphereRadius = 0.f;
}

void URocketLauncherComponent::UpdateHomingRocketData()
{
    HomingTargetsLocation.Empty();
    for (auto It = HomingTargets.CreateIterator(); It; ++It)
    {
        // Drop the entry when the rocket is gone, or when its target died: GC nulls the value of a
        // destroyed target (UPROPERTY map) while the rocket key is still valid (audit 2026-11-28 G5-1).
        AActor* Target = It.Value();
        if (It.Key().IsValid() == false || !IsValid(Target))
        {
            It.RemoveCurrent();
            continue;
        }

        HomingTargetsLocation.AddUnique(Target->GetActorLocation());
    }
}

void URocketLauncherComponent::ClearHomingRocketData()
{
    HomingTargets.Empty();
    HomingTargetsLocation.Empty();
}
