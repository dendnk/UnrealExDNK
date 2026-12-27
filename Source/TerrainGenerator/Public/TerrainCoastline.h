// Copyright 2026 [HeliAce: Denis Kruchok, Denis Romanovsky]. All rights reserved.

#pragma once

#include "CoreMinimal.h"
#include "TerrainHeightField.h"
#include "TerrainTypes.h"

/**
 * The land edge of an island land-width corridor as one closed polyline in local terrain space (HeliAce
 * specs/<status>-island-coastline-rebuild REQ-1): two straight sides at CenterY + LandPlusY and CenterY - LandMinusY,
 * joined by the rounded, seeded start and end caps, with the coastline noise moving each vertex along its normal.
 * Counter-clockwise in (X, Y); land is inside.
 */
struct TERRAINGENERATOR_API FIslandCoastline
{
	/** Vertices about Spacing apart; the last one joins back to the first. */
	TArray<FVector2D> Points;
	/** Outward unit normals per vertex. */
	TArray<FVector2D> Normals;
	/** 0 along the sides, easing to 1 at the back (start) tip over the start cap's arc; smooth along the coast. */
	TArray<float> BackShares;
	/** The same for the front (end) tip. */
	TArray<float> FrontShares;

	/** Builds the outline of a land-width island corridor (bDefineLandWidth, Params.Type Island). Empty if it isn't one. */
	static FIslandCoastline Build(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, float Spacing = 100.f);

	bool IsValid() const { return Points.Num() >= 3; }
	int32 Num() const { return Points.Num(); }

	/** Min and max X where the outline crosses the line at Y (both 0 if it doesn't). O(n). */
	FVector2D CrossingsAtY(float Y) const;

	/** Inside (land) by the crossing rule. O(n). */
	bool Contains(const FVector2D& P) const;

	/** Closest point on segment Index -> Index + 1: squared distance, the share along it, and the side (> 0 outside). */
	float SegmentDistanceSquared(int32 Index, const FVector2D& P, float& OutAlong, float& OutSide) const;

	/**
	 * Exact signed distance to the outline (> 0 inside, on land), searching only the segments within Radius vertices of
	 * Around; with the back/front shares interpolated at the closest point.
	 */
	float SignedDistanceNear(const FVector2D& P, int32 Around, int32 Radius, float* OutBackShare = nullptr, float* OutFrontShare = nullptr,
		int32* OutSegment = nullptr) const;

	/** SignedDistanceNear over every segment: the reference for tests. O(n). */
	float SignedDistanceBrute(const FVector2D& P, float* OutBackShare = nullptr, float* OutFrontShare = nullptr) const;

	/** Local X of the start cap's base: where the rounded start ends and the straight sides begin (was IslandStartCapEndX). */
	static float StartCapEndX(const FTerrainCorridor& Corridor, int32 Seed);
};

/**
 * Signed distance to an FIslandCoastline (REQ-2): a uniform raster holds each node's nearest coast vertex from an exact
 * Felzenszwalb-Huttenlocher feature transform. Sample() measures exactly against the coast segments around the nearest
 * vertices of the four surrounding nodes, so the distance is exact (and the waterline smooth) on any grid, at a few
 * segment checks per point.
 */
struct TERRAINGENERATOR_API FCoastDistanceField
{
	FVector2D Origin = FVector2D::ZeroVector;
	float Cell = 200.f;
	int32 NumX = 0;
	int32 NumY = 0;
	/** Nearest coast vertex per raster node (Origin + (X, Y) * Cell), row-major. */
	TArray<int32> Feature;

	/** Segments searched either side of a node's nearest vertex. */
	static constexpr int32 SearchRadius = 6;

	/** Covers Bounds (local terrain space) and the whole coast with nodes Cell apart. */
	void Build(const FIslandCoastline& Coast, const FBox2D& Bounds, float InCell = 200.f);

	bool IsValid() const { return NumX > 1 && NumY > 1 && Feature.Num() == NumX * NumY; }

	/** Signed distance at P (> 0 on land) with the back/front shares there. Points outside the raster clamp to it. */
	float Sample(const FIslandCoastline& Coast, const FVector2D& P, float* OutBackShare = nullptr, float* OutFrontShare = nullptr) const;
};
