#pragma once

#include "CoreMinimal.h"
#include "TerrainTypes.generated.h"

/** What a terrain actor builds. Picking a type in the editor applies its defaults (ATerrainGenerator::ApplyTypeDefaults). */
UENUM(BlueprintType)
enum class ETerrainType : uint8
{
	/** Land surrounded by sea: island mask on, water on, shallow inland ponds. */
	Island,
	/** Land to the mesh edges: no island mask, no water by default, dry valleys. */
	Continent,
	/** No ground at all, only the water plane (and its collision). */
	WaterOnly,
};

/** How a corridor's surroundings meet its strip. */
UENUM(BlueprintType)
enum class ETerrainCorridorBankMode : uint8
{
	/** Outside the strip, blend back to the raw terrain over Falloff. */
	BlendToRaw,
	/**
	 * Outside the strip, the ground is the strip's profile plus the terrain's own relief (relative to the centre
	 * line), eased in from zero at the strip edge over BankRamp. The surroundings rise and fall with the strip.
	 */
	FollowProfile,
};

/** What a FTerrainWaterGap carves (HeliAce lane-water-features). */
UENUM(BlueprintType)
enum class ETerrainWaterShape : uint8
{
	/** A sea channel across the whole width with rock banks (terrain-profile-features). */
	Channel,
	/**
	 * A closed lake with its own water level at the height of the ground around it and a beach ring all around: Islets[0]
	 * and IsletShapes[0] are its water outline (off-lane-ponds), or without them a rounded box around CenterY.
	 */
	Pond,
	/** Sea over [StartX, EndX] except the Islets, each with its own beach ring; land comes back past EndX. */
	Islets,
};

/**
 * An abrupt step in a corridor's profile: over [StartX, StartX + Run] the ground changes by Rise (negative = drops going
 * +X). It runs across the whole terrain width; the face is one grid cell (ATerrainGenerator::MakeGrid puts columns at both
 * edges), or with the corridor's CliffRoughness a few cells of a rough zone around it. Actor-local cm.
 */
USTRUCT(BlueprintType)
struct TERRAINGENERATOR_API FTerrainCliff
{
	GENERATED_BODY()

	/** X where the face starts. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Cliff")
	float StartX = 0.f;

	/** Horizontal width of the face, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Cliff", meta = (ClampMin = "1"))
	float Run = 200.f;

	/** Height change over the face going +X, cm: negative drops, positive climbs. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Cliff")
	float Rise = -500.f;

	/**
	 * Scales the corridor's CliffRoughness, CliffLipDepth and CliffToeDepth for this cliff (terrain-profile-features):
	 * 1 = as the corridor says, 0 = a clean face with no rough zone (terraces, pits: steps too close for a lip and toe).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Cliff", meta = (ClampMin = "0", ClampMax = "1"))
	float RoughnessScale = 1.f;

	float EndX() const { return StartX + FMath::Max(Run, 1.f); }
};

/**
 * A rock column on the corridor's centre line (terrain-profile-features): a 2-D bump added on top of the ground, not a
 * step across the whole width. Radial falloff from TopRadius (flat-ish top) to BaseRadius (where it meets the ground),
 * along Y scaled by YSquash (1 = round). Leaves the lane band on purpose (FTerrainHeightField::ExcursionZones). Actor-local cm.
 */
USTRUCT(BlueprintType)
struct TERRAINGENERATOR_API FTerrainSpire
{
	GENERATED_BODY()

	/** X of the column's centre. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Spire")
	float X = 0.f;

	/** Radius where the column meets the ground, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Spire", meta = (ClampMin = "100", Units = "cm"))
	float BaseRadius = 500.f;

	/** Radius of the top, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Spire", meta = (ClampMin = "50", Units = "cm"))
	float TopRadius = 200.f;

	/** Height of the top above the ground under the centre, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Spire", meta = (ClampMin = "0", Units = "cm"))
	float Height = 3000.f;

	/** Footprint along Y relative to X: 1 = round, 2 = twice as long across the lane. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Spire", meta = (ClampMin = "0.25"))
	float YSquash = 1.f;

	float MinX() const { return X - BaseRadius; }
	float MaxX() const { return X + BaseRadius; }
};

/**
 * HeliAce lane-water-features-findings: the shape of one islet around its lane box (FTerrainWaterGap::Islets). The box is
 * joined with a blob: an ellipse over Blob whose centre line is skewed and whose two sides are bent by noise (along X only,
 * so Blob.Min.Y/Max.Y are its exact reach). X actor-local, Y relative to the corridor's CenterY, cm.
 */
USTRUCT(BlueprintType)
struct TERRAINGENERATOR_API FTerrainIsletShape
{
	GENERATED_BODY()

	/** The blob's box; an invalid box = no blob, the islet is its lane box only. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Islet")
	FBox2D Blob = FBox2D(ForceInit);

	/** X shift of the blob's centre line over half its Y length; zero on the lane centre, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Islet")
	float Skew = 0.f;

	/** How far the islet may reach past its lane box along X beside the lane (never on the lane itself), cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Islet", meta = (ClampMin = "0", Units = "cm"))
	float Overhang = 0.f;

	/** Ground above this height over the water is eased down to it, cm; 0 = the terrain as built. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Islet", meta = (ClampMin = "0", Units = "cm"))
	float TopHeight = 0.f;

	/** Share of the ground's relief above TopHeight that stays: 0 = flat top, 1 = the terrain as built. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Islet", meta = (ClampMin = "0", ClampMax = "1"))
	float Relief = 0.f;

	/** Seed of the outline's noise. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Islet")
	int32 Seed = 0;
};

/**
 * A sea channel across the whole island (terrain-profile-features): over [StartX, StartX + Width] the ground is
 * Depth below the water level, with banks BankRun wide on both sides easing it back to the ground. Carved after the
 * coastline falloff; the coastline and run-ins don't see it. Leaves the lane band on purpose. Actor-local cm.
 */
USTRUCT(BlueprintType)
struct TERRAINGENERATOR_API FTerrainWaterGap
{
	GENERATED_BODY()

	/** X where the open water starts (the bottom of the near bank). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap")
	float StartX = 0.f;

	/** Length of the open water along X, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "100", Units = "cm"))
	float Width = 4000.f;

	/** Width of each bank along X, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "100", Units = "cm"))
	float BankRun = 1500.f;

	/** Depth of the channel floor below the water level, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "0", Units = "cm"))
	float Depth = 500.f;

	/**
	 * HeliAce lane-water-features: Channel = the fields above only. Pond: StartX/Width are the water's extent along X and
	 * HalfWidthY its half width across Y. Islets: StartX/Width are the sea's extent (from the main island's waterline to
	 * where land comes back) and Islets the land inside it. For both, BankRun is the shore ring on the land side and Depth
	 * the floor below the water level (a pond's own level, never down to the sea: FTerrainPondField).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap")
	ETerrainWaterShape Shape = ETerrainWaterShape::Channel;

	/** Pond without Islets: half the water's width across Y, around the corridor's CenterY, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "100", Units = "cm"))
	float HalfWidthY = 1500.f;

	/** Islets: each islet's waterline box; Pond: [0] is the water's box. X actor-local, Y relative to the corridor's CenterY, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap")
	TArray<FBox2D> Islets;

	/** Pond/Islets: dry beach from the waterline up to the corridor's BeachHeight, cm (inside BankRun). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "0", Units = "cm"))
	float BeachRun = 600.f;

	/** Pond/Islets: shallow shelf from the waterline out into the water before the drop to Depth, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "0", Units = "cm"))
	float ShelfRun = 400.f;

	/** Pond/Islets: each entry's shape, parallel to Islets; missing entries = the plain box (lane-water-features-findings). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap")
	TArray<FTerrainIsletShape> IsletShapes;

	/**
	 * Islets: the land at both ends of the sea ends in a rounded cap, this share of the land width beside the lane long; the
	 * lane strip still ends at StartX / EndX. The caps are cut past MinX/MaxX, beside the lane only. 0 = a straight coast.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap", meta = (ClampMin = "0", ClampMax = "1"))
	float CapShare = 0.f;

	/** Islets: seed of the caps' outline noise. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Water Gap")
	int32 CapSeed = 0;

	float EndX() const { return StartX + Width; }
	/** Moves the gap (and its islets) along X. */
	void ShiftX(float Delta)
	{
		StartX += Delta;
		for (FBox2D& Islet : Islets)
		{
			Islet = Islet.ShiftBy(FVector2D(Delta, 0.f));
		}
		for (FTerrainIsletShape& IsletShape : IsletShapes)
		{
			if (IsletShape.Blob.bIsValid)
			{
				IsletShape.Blob = IsletShape.Blob.ShiftBy(FVector2D(Delta, 0.f));
			}
		}
	}
	/** The whole carve on the lane, banks included (beside the lane, caps reach further: FTerrainHeightField::WaterCarveX). */
	float MinX() const { return StartX - BankRun; }
	float MaxX() const { return EndX() + BankRun; }
};

/**
 * A strip of shaped ground running along X at a fixed Y, in actor-local space.
 * Inside it the ground follows a smooth profile: clamped to [MinHeight, MaxHeight] above water and slope-limited
 * along X. Outside it blends back to the raw terrain over Falloff, or follows the profile (BankMode). Optionally caps
 * one side's height (e.g. to keep a camera view clear) and sets the island's width around it.
 */
USTRUCT(BlueprintType)
struct TERRAINGENERATOR_API FTerrainCorridor
{
	GENERATED_BODY()

	/** Y of the corridor centre line, local cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	float CenterY = 0.f;

	/** X range the corridor covers, local cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	float StartX = -10000.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	float EndX = 10000.f;

	/** Half-width (Y) of the fully shaped strip, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "0"))
	float HalfWidth = 1500.f;

	/** Distance over which the shaping blends back into the raw terrain, beyond HalfWidth and beyond StartX/EndX, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "0"))
	float Falloff = 3000.f;

	/** Corridor ground height range above the water level, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	float MinHeight = 100.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	float MaxHeight = 400.f;

	/**
	 * Scale the terrain's own rise and fall along the centre line (over StartX..EndX) into [MinHeight, MaxHeight]
	 * instead of clamping it. Clamping flattens the corridor wherever the terrain is mostly above or below the range;
	 * rescaling keeps its shape, only lower in amplitude.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	bool bRemapToRange = false;

	/**
	 * With bRemapToRange: how many times to rescale and slope-limit. The slope limit only lowers peaks, which shrinks
	 * the span; each further pass stretches it back toward the full range and limits again.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "1", ClampMax = "8", EditCondition = "bRemapToRange"))
	int32 RemapPasses = 1;

	/** Steepest the corridor profile may get along X, degrees. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "0", ClampMax = "89"))
	float MaxSlopeDeg = 10.f;

	/**
	 * With bRemapToRange: after rescaling, lower the whole profile toward MinHeight until this share of its steps
	 * (over StartX..EndX) is within MaxSlopeDeg; the slope limit then trims only the steepest rest. Keeps the hills'
	 * natural shape, so they differ in height and steepness instead of all becoming MaxSlopeDeg ramps up to MaxHeight.
	 * 0 = off (rescale to the full range, then limit).
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "0", ClampMax = "1", EditCondition = "bRemapToRange"))
	float SlopeFitShare = 0.f;

	/** Base noise frequency of the profile along X, 1/cm. 0 = the terrain's NoiseScale. Lower = fewer, longer hills. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "0"))
	float ProfileNoiseScale = 0.f;

	/** fBm octaves of the profile. 0 = the terrain's Octaves. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor", meta = (ClampMin = "0", ClampMax = "8"))
	int32 ProfileOctaves = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Banks")
	ETerrainCorridorBankMode BankMode = ETerrainCorridorBankMode::BlendToRaw;

	/** FollowProfile: distance past HalfWidth over which the terrain's relief eases in from zero, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Banks", meta = (ClampMin = "0", EditCondition = "BankMode == ETerrainCorridorBankMode::FollowProfile"))
	float BankRamp = 3000.f;

	/** FollowProfile: share of the terrain's relief added on the +Y side. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Banks", meta = (ClampMin = "0", EditCondition = "BankMode == ETerrainCorridorBankMode::FollowProfile"))
	float BankScalePlus = 1.f;

	/** FollowProfile: share of the terrain's relief added on the -Y side. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Banks", meta = (ClampMin = "0", EditCondition = "BankMode == ETerrainCorridorBankMode::FollowProfile"))
	float BankScaleMinus = 1.f;

	/**
	 * FollowProfile: steepest cross slope (across Y) right at the strip edge, degrees; it grows to BankMaxSlopeDeg at
	 * BankRamp. Limits the banks row by row outward from the edge. 0 = no limit.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Banks", meta = (ClampMin = "0", ClampMax = "89", EditCondition = "BankMode == ETerrainCorridorBankMode::FollowProfile"))
	float BankEdgeSlopeDeg = 0.f;

	/** FollowProfile with BankEdgeSlopeDeg: steepest cross slope from BankRamp outward, degrees. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Banks", meta = (ClampMin = "0", ClampMax = "89", EditCondition = "BankMode == ETerrainCorridorBankMode::FollowProfile"))
	float BankMaxSlopeDeg = 45.f;

	/**
	 * The corridor sets the island's width: within StartX..EndX, dry land runs from CenterY - LandMinusY to
	 * CenterY + LandPlusY (never below MinHeight above water), then a shore drops to the seabed. Island terrain only.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width")
	bool bDefineLandWidth = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "0", EditCondition = "bDefineLandWidth"))
	float LandPlusY = 4500.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "0", EditCondition = "bDefineLandWidth"))
	float LandMinusY = 10500.f;

	/** Shore width beyond the +Y land edge, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "1", EditCondition = "bDefineLandWidth"))
	float ShorePlusY = 2000.f;

	/** Shore width beyond the -Y land edge, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "1", EditCondition = "bDefineLandWidth"))
	float ShoreMinusY = 4000.f;

	/**
	 * Beach at the outer end of the +Y shore, cm (0 = none): the shore first descends to BeachHeight, then a gentle shelf
	 * runs down to the waterline before the drop to the seabed. Taken out of ShorePlusY, so the land edge doesn't move.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "0", EditCondition = "bDefineLandWidth"))
	float BeachWidthPlusY = 0.f;

	/** Beach at the outer end of the -Y shore, cm (0 = none). See BeachWidthPlusY. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "0", EditCondition = "bDefineLandWidth"))
	float BeachWidthMinusY = 0.f;

	/** Height of the beach's inner edge above the water level, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Land Width", meta = (ClampMin = "0", EditCondition = "bDefineLandWidth"))
	float BeachHeight = 80.f;

	/** The corridor profile ignores the island mask, so it stays dry through the shore band. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor")
	bool bOverrideShoreMask = true;

	/**
	 * One-sided height cap: for CenterY + CapFromY < Y <= CenterY + CapToY (signed, so negative values cap the -Y side),
	 * the ground stays at or below the corridor profile + CapClearance. Blends out over CapFalloff beyond CapToY.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Side Cap")
	bool bUseSideCap = false;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Side Cap", meta = (EditCondition = "bUseSideCap"))
	float CapFromY = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Side Cap", meta = (EditCondition = "bUseSideCap"))
	float CapToY = 5000.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Side Cap", meta = (EditCondition = "bUseSideCap"))
	float CapClearance = 0.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Side Cap", meta = (EditCondition = "bUseSideCap", ClampMin = "0"))
	float CapFalloff = 3000.f;

	/**
	 * Cliffs a run plans for this corridor (HeliAce TerrainRuntime::PlanCliffs): how many per island, at most
	 * CliffCountMax (0 = no cliffs), one per CliffLengthPerCount of the wave's length but at least CliffCountMin.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", ClampMax = "8"))
	int32 CliffCountMin = 1;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", ClampMax = "8"))
	int32 CliffCountMax = 0;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "1", Units = "cm"))
	float CliffLengthPerCount = 50000.f;

	/** Drop height range, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "1", Units = "cm"))
	float CliffHeightMin = 400.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "1", Units = "cm"))
	float CliffHeightMax = 1500.f;

	/** Face slope range, degrees. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "16", ClampMax = "89"))
	float CliffSlopeMinDeg = 60.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "16", ClampMax = "89"))
	float CliffSlopeMaxDeg = 75.f;

	/** Room kept free of enemies past a face's low (bottom) and high (top) edge, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", Units = "cm"))
	float CliffMarginLow = 1000.f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", Units = "cm"))
	float CliffMarginHigh = 300.f;

	/**
	 * Rough cliffs (HeliAce specs/<status>-terrain-cliff-drops REQ-10), scaling every amplitude: 0 = a flat face, one cell
	 * between its edges; 1 = a rough zone from CliffLipDepth behind the top edge to CliffToeDepth past the bottom edge,
	 * with ledges down the face, a broken lip and a scree toe, different on every row. The drop across the zone stays the
	 * cliff's Rise. FTerrainHeightField::CliffZone gives the zone.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", ClampMax = "1"))
	float CliffRoughness = 0.f;

	/** How far the rough zone reaches past the top edge into the high ground, cm. Keep it inside CliffMarginHigh. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", Units = "cm"))
	float CliffLipDepth = 250.f;

	/**
	 * How far the rough zone reaches past the bottom edge into the low ground, cm: the apron that eases the face into the
	 * low ground (finding #74). Keep it inside CliffMarginLow.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Corridor|Cliffs", meta = (ClampMin = "0", Units = "cm"))
	float CliffToeDepth = 800.f;

	/** The cliffs this corridor has now: set at run time per island, never saved. */
	UPROPERTY(Transient, VisibleInstanceOnly, BlueprintReadOnly, Category = "Corridor|Cliffs")
	TArray<FTerrainCliff> Cliffs;

	/** The rock columns this corridor has now (terrain-profile-features): set at run time per island, never saved. */
	UPROPERTY(Transient, VisibleInstanceOnly, BlueprintReadOnly, Category = "Corridor|Features")
	TArray<FTerrainSpire> Spires;

	/** The sea channels this corridor has now (terrain-profile-features): set at run time per island, never saved. */
	UPROPERTY(Transient, VisibleInstanceOnly, BlueprintReadOnly, Category = "Corridor|Features")
	TArray<FTerrainWaterGap> WaterGaps;

	/**
	 * Ponds beside the lane (HeliAce off-lane-ponds), Shape = Pond: scenery only. Kept apart from WaterGaps so no lane rule,
	 * keep-out or excursion zone sees them. Set at run time per island, never saved.
	 */
	UPROPERTY(Transient, VisibleInstanceOnly, BlueprintReadOnly, Category = "Corridor|Features")
	TArray<FTerrainWaterGap> SceneryPonds;
};
