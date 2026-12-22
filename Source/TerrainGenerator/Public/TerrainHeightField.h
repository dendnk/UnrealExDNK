#pragma once

#include "CoreMinimal.h"
#include "TerrainTypes.h"

/** Everything that shapes the height field. Mirrors ATerrainGenerator's properties; all values actor-local, cm. */
struct TERRAINGENERATOR_API FTerrainHeightParams
{
	ETerrainType Type = ETerrainType::Island;

	float SizeX = 200000.f;
	float SizeY = 200000.f;
	float MaxHeight = 4000.f;
	float MinLandHeight = 200.f;

	int32 Seed = 1337;
	float NoiseScale = 0.00004f;
	int32 Octaves = 4;
	float Persistence = 0.45f;
	float Lacunarity = 2.f;
	float Flatness = 1.6f;

	/** Share of ridged noise mixed into the high ground, 0..1 (0 = plain fBm). Corridor profiles ignore it. */
	float RidgeWeight = 0.f;
	/** Normalised height (0..1, before Flatness) where the ridges start to blend in. */
	float RidgeStart = 0.35f;

	float ShoreWidth = 0.2f;
	float SeaDepth = 1000.f;
	float CoastlineNoise = 0.6f;

	/** Added to Y wherever the 2D height and coastline noise is sampled (not the shore mask's distances). Lets the mesh
	 * move across Y while every seed keeps its ground: a shift of the actor by -D is cancelled by NoiseOriginY = D. */
	float NoiseOriginY = 0.f;

	/** The same along X (HeliAce island-back-coast T13): a mesh centred D further along X than its noise anchor sets
	 * NoiseOriginX = D, so the ground stays put in world X whatever the mesh's extents. */
	float NoiseOriginX = 0.f;

	float WaterLevel = 0.f;

	TArray<FTerrainCorridor> Corridors;
};

/**
 * Grid layout of a height field: NumX * NumY vertices, centred on the actor. Columns are StepX apart, except that
 * from column FineFrom on they are FineStepX apart: finer ground toward the +X end (an island's rounded end).
 * InsertColumns adds columns at given X (cliff edges); from then on the columns are an explicit list.
 */
struct TERRAINGENERATOR_API FTerrainGrid
{
	int32 NumX = 0;
	int32 NumY = 0;
	float StepX = 0.f;
	float StepY = 0.f;
	/** First column of the fine end; INDEX_NONE = every column StepX apart. */
	int32 FineFrom = INDEX_NONE;
	float FineStepX = 0.f;
	/** Explicit column positions, distance from the -X edge, ascending; empty = the regular layout above. */
	TArray<float> Columns;
	/** Explicit row positions, distance from the -Y edge, ascending; empty = every row StepY apart (see ThinRows). */
	TArray<float> Rows;

	/**
	 * FineLength > 0 with FineCellSizeX > 0: the columns over the last FineLength of the grid (starting at the first
	 * regular column inside it, so the columns before it sit exactly where a regular grid has them) are about
	 * FineCellSizeX apart.
	 */
	static FTerrainGrid Make(float SizeX, float SizeY, float CellSizeX, float CellSizeY, float FineLength = 0.f, float FineCellSizeX = 0.f);

	bool HasFineEnd() const { return FineFrom != INDEX_NONE && FineFrom < NumX - 1; }

	/** Local X of column X. */
	float ColumnX(int32 X, float SizeX) const;

	/** Distance from column X to column X + 1. */
	float StepAfter(int32 X) const
	{
		return !Columns.IsEmpty() ? Columns[X + 1] - Columns[X] : HasFineEnd() && X >= FineFrom ? FineStepX : StepX;
	}

	/**
	 * Adds a column at each local X in LocalXs (inside the grid) and drops the other columns closer than MinGap to one.
	 * LocalXs are cliff faces' edge pairs that don't overlap (start, end, start, end, ...); columns between a pair go too,
	 * so each face is one cell. FineFrom keeps pointing at the same position.
	 * With ClearSpans (local X min, max), the columns strictly inside a span go instead and LocalXs may be any columns
	 * (a rough cliff zone's: FTerrainHeightField::CliffColumnXs / CliffZoneSpans).
	 */
	void InsertColumns(TConstArrayView<float> LocalXs, float SizeX, float MinGap = 100.f, TConstArrayView<FVector2D> ClearSpans = {});

	/** Index of the column at local X (within Tolerance), INDEX_NONE if there is none. */
	int32 FindColumn(float LocalX, float SizeX, float Tolerance = 1.f) const;

	/** Fractional column at local X, clamped to [0, NumX - 1]. */
	float ColumnAt(float LocalX, float SizeX) const;

	/** Local Y of row Y. */
	float RowY(int32 Y, float SizeY) const
	{
		return -SizeY * 0.5f + (!Rows.IsEmpty() ? Rows[Y] : Y * StepY);
	}

	/** Fractional row at local Y, clamped to [0, NumY - 1]. */
	float RowAt(float LocalY, float SizeY) const;

	/**
	 * Keeps every row with local Y in [FineFromY, FineToY] (and one row past each end, so the band's edge cells stay
	 * StepY wide), plus every Every-th row and both edges elsewhere: fewer triangles on background ground. The kept rows
	 * sit exactly where the regular grid has them, so ground inside the band is unchanged. StepY stays the fine spacing.
	 * Rows at KeepYs (local Y, nearest row) stay too: lines a check samples exactly, like a land-width edge.
	 */
	void ThinRows(float FineFromY, float FineToY, int32 Every, float SizeY, TConstArrayView<float> KeepYs = {});
};

/**
 * Where an island land-width corridor's coast and lane run-in sit on its centre line, local X (HeliAce
 * island-coastline-rebuild REQ-5, REQ-8). The lane rules hold from RunInEndX to RunInStartX; outside that the lane runs
 * in from beach height at the tips at no more than 8 degrees.
 */
struct FIslandCoastInfo
{
	bool bValid = false;
	/** Where the coastline crosses the centre line behind and past the lane. */
	float BackTipX = 0.f;
	float FrontTipX = 0.f;
	/** Where the back run-in ends and the front one starts: the lane follows its own profile in between. */
	float RunInEndX = 0.f;
	float RunInStartX = 0.f;
	/**
	 * The clear start's reach (island-coastline-rebuild REQ-6): within it the lane rises at most 8 deg, so a feature there
	 * would pull the run-in along (terrain-profile-features T15b). BackTipX + ClearLength and FrontTipX - ClearLength.
	 */
	float ClearEndX = 0.f;
	float ClearStartX = 0.f;
};

/**
 * The ponds of a height field (HeliAce off-lane-ponds): every pond lies at its own level, so the ground alone doesn't say
 * where its water is. FTerrainHeightField::Build fills it next to the heights, same layout. Empty without ponds.
 */
struct TERRAINGENERATOR_API FTerrainPondField
{
	struct FPond
	{
		/** Water surface, local Z. */
		float Level = 0.f;
		/** Beside the lane (FTerrainCorridor::SceneryPonds), not one of the lane's own. */
		bool bScenery = false;
		/** Vertex ranges (inclusive) holding every vertex of this pond. */
		FIntPoint Min = FIntPoint::ZeroValue;
		FIntPoint Max = FIntPoint(-1, -1);
		/** A point in the open water, local XY. */
		FVector2D Centre = FVector2D::ZeroVector;
		/** The shore profile, for the look of the water (depth by distance). */
		float BeachRun = 0.f;
		float ShelfRun = 0.f;
		float BankRun = 0.f;
		float BeachHeight = 0.f;
	};

	/** ShoreDistance of a vertex no pond shaped, cm. */
	static constexpr float FarFromPonds = 10000.f;

	TArray<FPond> Ponds;
	/** Per vertex: signed distance to the pond's waterline, cm: + on land, - in the water. */
	TArray<float> ShoreDistance;
	/** Per vertex: the pond that shaped it, -1 = none. */
	TArray<int8> PondIndex;

	void Reset()
	{
		Ponds.Reset();
		ShoreDistance.Reset();
		PondIndex.Reset();
	}
	bool IsEmpty() const { return Ponds.IsEmpty(); }
	/** Vertex V is in the water of pond Pond. */
	bool IsWet(int32 V, int32 Pond) const { return PondIndex[V] == Pond && ShoreDistance[V] < 0.f; }
	/** The pond whose surface has the grid cell from vertex (X, Y) to (X + 1, Y + 1): one with a wet corner. INDEX_NONE = none. */
	int32 PondOfCell(const FTerrainGrid& Grid, int32 X, int32 Y) const;
	/** True when a circle at local P comes closer than ShoreMargin to a pond's water. */
	bool Touches(const FTerrainGrid& Grid, float SizeX, float SizeY, const FVector2D& P, float Radius, float ShoreMargin) const;
};

/** Pure height maths: no world, no components, so it can be tested headless. */
struct TERRAINGENERATOR_API FTerrainHeightField
{
	/**
	 * Fills OutHeights (row-major, Y * NumX + X) with heights relative to the actor.
	 * Order: raw fBm -> island mask (Island only) -> corridors (clamp, slope limit, side cap).
	 * WaterOnly gives an empty array. OutPonds: the ponds' levels and water, for the caller that draws them.
	 */
	static void Build(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, TArray<float>& OutHeights, FTerrainPondField* OutPonds = nullptr);

	/**
	 * HeliAce off-lane-ponds: the lowest ground a pond lies in, cm above the water level: lower lane ground is raised to it,
	 * so the pond is past its opaque depth and its bed still clears the sea.
	 */
	static constexpr float PondMinGround = 550.f;

	/** Y range (min, max) of a pond's water outline, relative to the corridor's CenterY, shore ring not included. */
	static FVector2D PondReachY(const FTerrainWaterGap& Pond);

	/**
	 * True when a grid cell splits along V0 -> V3 instead of V1 -> V2: the diagonal whose corners differ less in height,
	 * so contours such as the waterline follow the ground (HeliAce island-back-coast REQ-10); ties keep V1 -> V2.
	 * Corners: V0 (X, Y), V1 (X + 1, Y), V2 (X, Y + 1), V3 (X + 1, Y + 1). BuildMesh and SampleGrid both use it.
	 */
	static bool SplitsAlongV0V3(float H0, float H1, float H2, float H3)
	{
		return FMath::Abs(H0 - H3) < FMath::Abs(H1 - H2);
	}

	/** Height at a local XY point, interpolated on the same triangle split the mesh uses (SplitsAlongV0V3). */
	static float SampleGrid(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeX, float SizeY, float LocalX, float LocalY);

	/** SampleGrid with the fractional column (Grid.ColumnAt) already known. The grid must be valid for Heights. */
	static float SampleGridAtColumn(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeY, float FX, float LocalY);

	/** Noise offset derived from the seed, exactly as the generator has always done it. */
	static FVector2D MakeNoiseOffset(int32 Seed);

	/** Height before corridors. bApplyMask = false skips the island mask (Continent, or corridors overriding the shore). */
	static float SampleBase(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, float X, float Y, bool bApplyMask);

	/**
	 * Baked ambient occlusion per vertex (same layout as Heights), 0 = open .. 1 = enclosed: how far each vertex lies below
	 * the mean ground on two rings around it (Radius and Radius / 2, 8 samples each), relative to Depth.
	 * Valleys and slope bottoms get > 0; flat ground, slopes and ridges 0. Radius or Depth <= 0 gives all zeros.
	 */
	static void ComputeOcclusion(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeX, float SizeY, float Radius, float Depth,
		TArray<float>& OutOcclusion);

	/**
	 * Path mask of a corridor at a local XY point, 0..1: a linear tent across Y (1 on the centre line, 0 at HalfWidth),
	 * faded out over the corridor's Falloff beyond StartX..EndX.
	 */
	static float PathWeight(const FTerrainCorridor& Corridor, float HalfWidth, float LocalX, float LocalY);

	/**
	 * Local X of every cliff column of every corridor, where ATerrainGenerator::MakeGrid inserts them: both face edges, and
	 * with CliffRoughness the zone's outer edges, 3-5 columns inside the face, a mid lip column and the toe apron's columns
	 * (positions fixed per cliff).
	 */
	static TArray<float> CliffColumnXs(TConstArrayView<FTerrainCorridor> Corridors);

	/**
	 * A rough cliff's zone columns (local X, as CliffColumnXs) and how much of the face's rock each one takes, 0..1: 1 from
	 * the top edge to the bottom edge, easing to 0 at the zone's outer columns across the lip and the toe (finding #74).
	 * Empty without CliffRoughness.
	 */
	static void CliffZoneRockRamp(const FTerrainCorridor& Corridor, const FTerrainCliff& Cliff, TArray<float>& OutXs, TArray<float>& OutRamp);

	/**
	 * How far a row at PY has softened the corridor's cliffs, 0..1: 0 in the lane, on the camera side (+Y) and in the near
	 * band beside the lane; 1 where the far rows' cliffs have widened into hills (HeliAce far-row-cliff-merge). The
	 * cliff's rock texture and rough shaping fade by 1 - this. 0 for a corridor without cliffs.
	 */
	static float FarCliffBlend(const FTerrainCorridor& Corridor, float PY);

	/**
	 * The corridor cliffs' summed step at local (PX, PY) as a far row builds it: the widened, eased, wandering faces that
	 * replace the lane's step where FarCliffBlend > 0. 0 where the blend is 0 (lane, near band, camera side).
	 */
	static float FarCliffStep(const FTerrainCorridor& Corridor, float PX, float PY);

	/** Every cliff's zone (CliffZone) as (min X, max X): no other column stays inside one. */
	static TArray<FVector2D> CliffZoneSpans(TConstArrayView<FTerrainCorridor> Corridors);

	/**
	 * Local X range (min, max) of a cliff's shaped ground: the face, plus with the corridor's CliffRoughness the lip on the
	 * high side and the toe on the low side (REQ-10 of HeliAce's terrain-cliff-drops). Nothing but the cliff goes in here.
	 */
	static FVector2D CliffZone(const FTerrainCorridor& Corridor, const FTerrainCliff& Cliff);

	/**
	 * terrain-profile-features: the X ranges (min, max) where the corridor's ground leaves its band on purpose: every spire's
	 * base and every water gap with its banks. Lane-band and hill checks skip them.
	 */
	static TArray<FVector2D> ExcursionZones(const FTerrainCorridor& Corridor);

	/**
	 * HeliAce lane-water-features-findings: X range (min, max) of everything a water gap carves: MinX..MaxX, plus an islet
	 * chain's rounded caps, which cut into the land beside the lane past those two (FTerrainWaterGap::CapShare).
	 */
	static FVector2D WaterCarveX(const FTerrainCorridor& Corridor, const FTerrainWaterGap& Gap);

	/**
	 * HeliAce lane-water-features: the X ranges where no decoration may stand at all: every spire's base and every Channel
	 * water gap with its banks. Ponds and islet chains aren't listed: their water is kept clear by the decorations'
	 * height-above-water test, so their banks and islet tops can still hold trees.
	 */
	static TArray<FVector2D> DecorationKeepOutZones(const FTerrainCorridor& Corridor);

	/**
	 * Local X where an island land-width corridor's rounded start ends and its straight, full-width sides begin (HeliAce
	 * island-back-coast REQ-2). Before it the land narrows to the shore, which meets the centre line at StartX.
	 */
	static float IslandStartCapEndX(const FTerrainCorridor& Corridor, int32 Seed);

	/**
	 * The coast and run-in of an island land-width corridor on Grid (the grid its heights are built on); bValid false for
	 * anything else. Builds the coastline and the lane profile: about a millisecond.
	 */
	static FIslandCoastInfo IslandCoastInfo(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, const FTerrainGrid& Grid);

	/** Darkens a soft round patch: InOutDarkness[v] = max(itself, Strength * (1 - d / Radius)^2) for vertices within Radius of Center. */
	static void AddContactDarkening(const FTerrainGrid& Grid, float SizeX, float SizeY, const FVector2D& Center, float Radius, float Strength,
		TArray<float>& InOutDarkness);
};
