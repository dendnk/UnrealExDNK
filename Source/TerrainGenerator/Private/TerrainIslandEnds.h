// Copyright 2026 [HeliAce: Denis Kruchok, Denis Romanovsky]. All rights reserved.

#pragma once

#include "CoreMinimal.h"

/**
 * The rounded ends of an island land-width corridor: their lengths and seeded outlines (peninsulas, a bay, wobbles).
 * Shared by the coastline (TerrainCoastline.cpp) and the height field. Defined in TerrainCoastline.cpp.
 */
namespace TerrainIslandEnds
{
	/** Length of the island's end past the corridor's EndX, before its bumps, as a share of the land's half-width. */
	constexpr float EndCapShare = 0.9f;

	/**
	 * Length of the island's rounded start as a share of the land's half-width (~45 m on the run island). It is placed
	 * (IslandStartCapEndX) so its outline crosses the corridor's centre line exactly at StartX: the lane's land stops at
	 * StartX (HeliAce island-back-coast D7) while the far sides round off ahead of it.
	 */
	constexpr float StartCapShare = 0.6f;

	/** A bump on the outline of an island's end: a peninsula (Amount > 0) or a bay (< 0). Angles in radians, 0 = outward along X. */
	struct FEndBump
	{
		float Angle = 0.f;
		float Width = 0.2f;
		float Amount = 0.f;
	};

	using FEndBumps = TArray<FEndBump, TInlineAllocator<10>>;

	/**
	 * One or two peninsulas and a bay, seeded per island, at least 0.6 rad apart, plus a few small wobbles anywhere round
	 * the end, so its coast is irregular instead of an even curve.
	 */
	FEndBumps MakeEndBumps(int32 Seed);

	/** The island start's own bumps (HeliAce island-back-coast REQ-2), not a mirror of the end's. */
	FEndBumps MakeStartBumps(int32 Seed);

	/**
	 * Outline radius of the island's end at angle Psi (0 = straight out along X, +-pi/2 = the straight sides), in units of
	 * the land's half-width: 1 plus the bumps, faded out toward the sides so the outline joins them without a kink.
	 */
	float EndRadius(TConstArrayView<FEndBump> Bumps, float Psi);
}
