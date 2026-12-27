// Copyright 2024 [UnrealExDNK: Denis Kruchok]. All rights reserved.

#include "UI/UserWidgetSpawnerComponent.h"
#include "Blueprint/UserWidget.h"
#include "IOwningActorInterface.h"
#include "UnrealExDNKUtils.h"


UUserWidgetSpawnerComponent::UUserWidgetSpawnerComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
}

void UUserWidgetSpawnerComponent::BeginPlay()
{
	Super::BeginPlay();

    if (bShouldHaveUIWidget)
    {
        CreateAndAttachWidget();
    }
}

void UUserWidgetSpawnerComponent::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
    // The viewport keeps the widget alive: take it off with the owning actor so a respawn does not stack a second one (G10-8).
    if (IsValid(WidgetInstance))
    {
        WidgetInstance->RemoveFromParent();
    }
    WidgetInstance = nullptr;

    Super::EndPlay(EndPlayReason);
}

void UUserWidgetSpawnerComponent::CreateAndAttachWidget()
{
    if (IsValid(UIClass) == false)
    {
        return;
    }

    OwningPlayerController = UUnrealExDNKUtils::GetPlayerController(GetOwner());
    if (OwningPlayerController.IsValid() == false)
    {
        return;
    }

    WidgetInstance = CreateWidget<UUserWidget>(OwningPlayerController.Get(), UIClass);
    if (IsValid(WidgetInstance))
    {
        if (IOwningActorInterface* OwningActorInterface = Cast<IOwningActorInterface>(WidgetInstance))
        {
            OwningActorInterface->Execute_SetOwningActor(WidgetInstance, GetOwner());
        }

        WidgetInstance->AddToViewport();
    }
}
