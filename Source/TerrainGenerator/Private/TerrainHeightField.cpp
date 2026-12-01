#include "TerrainHeightField.h"

#include "Algo/AnyOf.h"
#include "Algo/BinarySearch.h"
#include "Math/RandomStream.h"

namespace
{
	/** 1 while Dist <= Inner, smoothly down to 0 at Inner + Falloff. */
	float FalloffWeight(float Dist, float Inner, float Falloff)
	{
		if (Dist <= Inner)
		{
			return 1.f;
		}
		if (Falloff <= 0.f)
		{
			return 0.f;
		}
		return 1.f - FMath::SmoothStep(0.f, 1.f, (Dist - Inner) / Falloff);
	}

	/** Rescales Profile so its min..max over the corridor's X range spans [Low, High]. */
	void RemapProfile(const FTerrainGrid& Grid, float HalfX, float StartX, float EndX, float Low, float High, TArray<float>& Profile)
	{
		float BaseMin = TNumericLimits<float>::Max();
		float BaseMax = TNumericLimits<float>::Lowest();
		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			const float PX = Grid.ColumnX(X, HalfX * 2.f);
			if (PX >= StartX && PX <= EndX)
			{
				BaseMin = FMath::Min(BaseMin, Profile[X]);
				BaseMax = FMath::Max(BaseMax, Profile[X]);
			}
		}
		const float BaseRange = BaseMax - BaseMin;
		for (float& H : Profile)
		{
			// Columns outside StartX..EndX (falloff only) extrapolate and are then clamped like the rest.
			H = BaseRange > UE_KINDA_SMALL_NUMBER ? Low + (H - BaseMin) / BaseRange * (High - Low) : (Low + High) * 0.5f;
		}
	}

	/**
	 * Scales Profile toward Low until the given share of its steps over StartX..EndX is at most MaxStep (never up).
	 * Uniform vertical scaling keeps the profile's shape: hills stay rounded and of different heights.
	 */
	void FitProfileSlope(const FTerrainGrid& Grid, float HalfX, float StartX, float EndX, float Low, float MaxStep, float Share,
		const TBitArray<>& Faces, TArray<float>& Profile)
	{
		TArray<float> Steps;
		for (int32 X = 1; X < Grid.NumX; ++X)
		{
			const float PX = Grid.ColumnX(X, HalfX * 2.f);
			if (PX - Grid.StepAfter(X - 1) >= StartX && PX <= EndX && !Faces[X - 1])
			{
				// As a StepX-long step: columns inserted at cliff edges make some steps shorter (exact for the others).
				Steps.Add(FMath::Abs(Profile[X] - Profile[X - 1]) * (Grid.StepX / Grid.StepAfter(X - 1)));
			}
		}
		if (Steps.IsEmpty())
		{
			return;
		}
		Steps.Sort();
		const float Step = Steps[FMath::Clamp(FMath::FloorToInt(Steps.Num() * Share), 0, Steps.Num() - 1)];
		if (Step <= MaxStep)
		{
			return;
		}
		const float Scale = MaxStep / Step;
		for (float& H : Profile)
		{
			H = Low + (H - Low) * Scale;
		}
	}

	/**
	 * Lowers Profile so neighbouring columns never differ by more than MaxSlope times their distance. Lowering only (a
	 * forward and a backward pass) keeps every value inside its range and gives min_j(P[j] + MaxSlope * |x_i - x_j|),
	 * which is slope-limited. A cliff face (Faces[X]: the cell X -> X + 1) counts as zero length: the smooth profile is
	 * level across it, so the face gets exactly its cliff's slope once the step is added.
	 */
	void LimitProfileSlope(const FTerrainGrid& Grid, float MaxSlope, const TBitArray<>& Faces, TArray<float>& Profile)
	{
		auto Length = [&](int32 X) { return Faces[X] ? 0.f : Grid.StepAfter(X); };
		for (int32 X = 1; X < Profile.Num(); ++X)
		{
			Profile[X] = FMath::Min(Profile[X], Profile[X - 1] + MaxSlope * Length(X - 1));
		}
		for (int32 X = Profile.Num() - 2; X >= 0; --X)
		{
			Profile[X] = FMath::Min(Profile[X], Profile[X + 1] + MaxSlope * Length(X));
		}
	}

	/**
	 * Corridor profile per grid column: base height on the centre line (with the corridor's own noise frequency, if
	 * set), clamped (or with bRemapToRange, rescaled from its own min..max over StartX..EndX) to the corridor's range,
	 * then slope-limited. With RemapPasses > 1, rescale and limit again to win back the span the limit took. With
	 * SlopeFitShare, each rescale is followed by a uniform lowering that keeps the hills' shape (FitProfileSlope).
	 * Cliffs: the smooth profile is shaped inside the range shrunk by the cliffs' cumulative step envelope, level across
	 * each face, then the steps are added, so the result stays in range and every face has its cliff's exact rise.
	 */
	void BuildCorridorProfile(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, const FTerrainGrid& Grid,
		const FTerrainCorridor& Corridor, TArray<float>& OutProfile, TArray<float>* OutSmooth = nullptr)
	{
		const float HalfX = Params.SizeX * 0.5f;
		const bool bApplyMask = Params.Type == ETerrainType::Island && !Corridor.bOverrideShoreMask;
		const float Low = Params.WaterLevel + FMath::Min(Corridor.MinHeight, Corridor.MaxHeight);
		const float High = Params.WaterLevel + FMath::Max(Corridor.MinHeight, Corridor.MaxHeight);
		const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
		const float EndX = FMath::Max(Corridor.StartX, Corridor.EndX);

		FTerrainHeightParams ProfileParams = Params;
		// The lane keeps its rolling profile (and its tested rules); ridges only shape the ground beside it.
		ProfileParams.RidgeWeight = 0.f;
		if (Corridor.ProfileNoiseScale > 0.f)
		{
			ProfileParams.NoiseScale = Corridor.ProfileNoiseScale;
		}
		if (Corridor.ProfileOctaves > 0)
		{
			ProfileParams.Octaves = Corridor.ProfileOctaves;
		}

		OutProfile.SetNumUninitialized(Grid.NumX);
		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			OutProfile[X] = FTerrainHeightField::SampleBase(ProfileParams, NoiseOffset, Grid.ColumnX(X, Params.SizeX), Corridor.CenterY, bApplyMask);
		}

		// Step offset per column (sum of the rises behind it, linear across a face) and the face cells.
		TArray<float> Steps;
		Steps.Init(0.f, Grid.NumX);
		TBitArray<> Faces(false, Grid.NumX);
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			const float Run = FMath::Max(Cliff.Run, 1.f);
			for (int32 X = 0; X < Grid.NumX; ++X)
			{
				Steps[X] += Cliff.Rise * FMath::Clamp((Grid.ColumnX(X, Params.SizeX) - Cliff.StartX) / Run, 0.f, 1.f);
			}
			// The whole zone (the face, plus a rough cliff's lip and toe) is level in the smooth profile: across it the
			// ground changes by exactly the cliff's Rise, and ApplyCliffRoughness shapes it from there.
			const FVector2D Zone = FTerrainHeightField::CliffZone(Corridor, Cliff);
			const int32 First = Grid.FindColumn(Zone.X, Params.SizeX);
			const int32 Last = Grid.FindColumn(Zone.Y, Params.SizeX);
			if (First != INDEX_NONE && Last != INDEX_NONE)
			{
				for (int32 X = First; X < Last; ++X)
				{
					Faces[X] = true;
				}
			}
		}
		float StepsMin = 0.f;
		float StepsMax = 0.f;
		for (const float S : Steps)
		{
			StepsMin = FMath::Min(StepsMin, S);
			StepsMax = FMath::Max(StepsMax, S);
		}
		float SmoothLow = Low - StepsMin;
		float SmoothHigh = High - StepsMax;
		if (SmoothHigh < SmoothLow)
		{
			// Steps taller than the range: the smooth part goes flat in the middle of what is left.
			SmoothLow = SmoothHigh = (SmoothLow + SmoothHigh) * 0.5f;
		}

		const float MaxSlope = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(Corridor.MaxSlopeDeg, 0.f, 89.f)));
		// The fine end starts past the lane, so every step over StartX..EndX is StepX long.
		const float MaxStep = MaxSlope * Grid.StepX;
		const int32 Passes = Corridor.bRemapToRange ? FMath::Clamp(Corridor.RemapPasses, 1, 8) : 1;
		for (int32 Pass = 0; Pass < Passes; ++Pass)
		{
			if (Corridor.bRemapToRange)
			{
				RemapProfile(Grid, HalfX, StartX, EndX, SmoothLow, SmoothHigh, OutProfile);
				if (Corridor.SlopeFitShare > 0.f)
				{
					FitProfileSlope(Grid, HalfX, StartX, EndX, SmoothLow, MaxStep, Corridor.SlopeFitShare, Faces, OutProfile);
				}
			}
			for (float& H : OutProfile)
			{
				H = FMath::Clamp(H, SmoothLow, SmoothHigh);
			}
			LimitProfileSlope(Grid, MaxSlope, Faces, OutProfile);
		}

		if (OutSmooth != nullptr)
		{
			*OutSmooth = OutProfile;
		}
		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			OutProfile[X] += Steps[X];
		}
	}

	/**
	 * FollowProfile banks, one grid column across Y: walking outward from each strip edge, each row may differ from the
	 * previous one by at most the cross slope, which grows from BankEdgeSlopeDeg at the edge to BankMaxSlopeDeg at
	 * BankRamp. Keeps the edge free of creases while the relief further out stays rough.
	 */
	void LimitBankSlope(const FTerrainCorridor& Corridor, const FTerrainGrid& Grid, float HalfY, TArray<float>& Column)
	{
		const float EdgeDeg = FMath::Clamp(Corridor.BankEdgeSlopeDeg, 0.f, 89.f);
		const float MaxDeg = FMath::Clamp(FMath::Max(Corridor.BankMaxSlopeDeg, EdgeDeg), 0.f, 89.f);
		auto MaxStepAt = [&](float Past)
		{
			const float T = Corridor.BankRamp > 0.f ? FMath::Clamp(Past / Corridor.BankRamp, 0.f, 1.f) : 1.f;
			return FMath::Tan(FMath::DegreesToRadians(FMath::Lerp(EdgeDeg, MaxDeg, T)));
		};
		auto PastAt = [&](int32 Y) { return FMath::Abs(Grid.RowY(Y, HalfY * 2.f) - Corridor.CenterY) - Corridor.HalfWidth; };
		auto Limit = [&](int32 Y, int32 Prev)
		{
			// The step's inner end sets its slope, so the first row past the edge gets exactly BankEdgeSlopeDeg.
			const float Step = MaxStepAt(PastAt(Prev)) * FMath::Abs(Grid.RowY(Y, HalfY * 2.f) - Grid.RowY(Prev, HalfY * 2.f));
			Column[Y] = FMath::Clamp(Column[Y], Column[Prev] - Step, Column[Prev] + Step);
		};
		for (int32 Y = 1; Y < Grid.NumY; ++Y)
		{
			if (Grid.RowY(Y, HalfY * 2.f) > Corridor.CenterY && PastAt(Y) > 0.f)
			{
				Limit(Y, Y - 1);
			}
		}
		for (int32 Y = Grid.NumY - 2; Y >= 0; --Y)
		{
			if (Grid.RowY(Y, HalfY * 2.f) < Corridor.CenterY && PastAt(Y) > 0.f)
			{
				Limit(Y, Y + 1);
			}
		}
	}

	/** Length of the island's end past the corridor's EndX, before its bumps, as a share of the land's half-width. */
	constexpr float EndCapShare = 0.9f;

	/**
	 * Narrowest beach shelf on any coast (bDefineLandWidth), and the width the island's end grows it to at its tip, cm.
	 * The mesh's waterline is only smooth where the ground runs through the water on an even slope at least two grid
	 * cells wide, so every shelf runs on below the water to ShelfEndDepth (ShoreHeight).
	 */
	constexpr float MinBeachWidth = 1500.f;
	// HeliAce island-back-coast REQ-8: 30 m -> 70 m, so both ends sink slowly through the visible shallows (ShoreHeight's
	// even end slope) instead of a ~50 deg drop over the last few metres.
	constexpr float EndCapBeachWidth = 7000.f;
	// The island's back (its start) stays short (REQ-1: dry land ends within one start cap behind the lane's start), so
	// its tip gets a narrower beach (user 2026-11-30: after T13 moved the noise, 70 m reached 45 m behind the lane; 45 m left the visible band too short).
	constexpr float StartCapBeachWidth = 5500.f;

	/**
	 * Length of the island's rounded start as a share of the land's half-width (~45 m on the run island). It is placed
	 * (StartCapBase) so its outline crosses the corridor's centre line exactly at StartX: the lane's land stops at StartX
	 * (HeliAce island-back-coast D7) while the far sides round off ahead of it.
	 */
	constexpr float StartCapShare = 0.6f;

	/** Most of the shore a beach may take; past it the shore widens, so the land still descends to the beach. */
	constexpr float MaxBeachShare = 0.75f;

	/** A bump on the outline of an island's end: a peninsula (Amount > 0) or a bay (< 0). Angles in radians, 0 = +X. */
	struct FEndBump
	{
		float Angle = 0.f;
		float Width = 0.2f;
		float Amount = 0.f;
	};

	using FEndBumps = TArray<FEndBump, TInlineAllocator<10>>;

	/**
	 * One or two peninsulas and a bay, seeded per island, at least 0.6 rad apart, plus a few small wobbles anywhere round
	 * the end, so its coast is irregular like the island's start instead of an even curve.
	 */
	FEndBumps MakeEndBumps(int32 Seed)
	{
		FRandomStream Stream(HashCombine(GetTypeHash(Seed), 0x51A4DEu));
		FEndBumps Bumps;
		auto Add = [&Stream, &Bumps](float AngleLimit, float MinWidth, float MaxWidth, float MinAmount, float MaxAmount)
		{
			for (int32 Try = 0; Try < 32; ++Try)
			{
				const float Angle = float(Stream.FRandRange(-AngleLimit, AngleLimit));
				if (!Bumps.ContainsByPredicate([Angle](const FEndBump& Bump) { return FMath::Abs(Bump.Angle - Angle) < 0.6f; }))
				{
					const float Width = float(Stream.FRandRange(MinWidth, MaxWidth));
					const float Amount = float(Stream.FRandRange(MinAmount, MaxAmount));
					Bumps.Add({ Angle, Width, Amount });
					return;
				}
			}
		};
		// Peninsulas point mostly along +X, so they stay inside the mesh; the bay may sit further round.
		const int32 Peninsulas = Stream.RandRange(1, 2);
		for (int32 Index = 0; Index < Peninsulas; ++Index)
		{
			Add(0.55f, 0.2f, 0.28f, 0.25f, 0.5f);
		}
		Add(0.9f, 0.22f, 0.32f, -0.4f, -0.25f);
		constexpr int32 Wobbles = 6;
		for (int32 Index = 0; Index < Wobbles; ++Index)
		{
			const float Angle = float(Stream.FRandRange(-1.3f, 1.3f));
			const float Width = float(Stream.FRandRange(0.12f, 0.2f));
			const float Amount = float(Stream.FRandRange(0.06f, 0.14f)) * (Stream.FRand() < 0.5f ? -1.f : 1.f);
			Bumps.Add({ Angle, Width, Amount });
		}
		return Bumps;
	}

	/**
	 * Outline radius of the island's end at angle Psi (0 = along +X, +-pi/2 = the straight sides), in units of the land's
	 * half-width: 1 plus the bumps, faded out toward the sides so the outline joins them without a kink.
	 */
	FEndBumps MakeStartBumps(int32 Seed)
	{
		return MakeEndBumps(static_cast<int32>(HashCombine(GetTypeHash(Seed), 0x57A27u)));
	}

	float EndRadius(TConstArrayView<FEndBump> Bumps, float Psi)
	{
		float Sum = 0.f;
		for (const FEndBump& Bump : Bumps)
		{
			Sum += Bump.Amount * FMath::Exp(-0.5f * FMath::Square((Psi - Bump.Angle) / Bump.Width));
		}
		float Extra = FMath::Square(FMath::Cos(Psi)) * Sum;
		if (Extra > 0.f)
		{
			// Never wider across Y than the land itself (radius * |sin Psi| <= 1), approached smoothly.
			const float Room = 1.f / FMath::Max(FMath::Abs(FMath::Sin(Psi)), UE_KINDA_SMALL_NUMBER) - 1.f;
			Extra = Room * FMath::Tanh(Extra / FMath::Max(Room, UE_KINDA_SMALL_NUMBER));
		}
		return 1.f + Extra;
	}

	/** Where a point sits against the land edge (bDefineLandWidth): how far past it, and the shore and beach widths there. */
	struct FShorePoint
	{
		float Past = 0.f;
		float Shore = 1.f;
		float Beach = 0.f;
		/** 0 up to EndX, eases to 1 over the end's base length: the land slopes down to the lane's lowest height with it. */
		float Cap = 0.f;
	};

	/**
	 * Up to EndX the land runs from CenterY - LandMinusY to CenterY + LandPlusY. Past EndX it ends in a half-ellipse around
	 * the land's middle line, EndCapShare of the land's half-width long, with seeded peninsulas and a bay (EndRadius), so
	 * the island's end is round and natural from above instead of cut square. Past is a distance from the outline (the
	 * radius gap divided by its gradient), so the shore keeps its width around the bumps. In the end, the shore and beach
	 * widths blend between the two sides, and the beach widens toward the tip (EndCapBeachWidth).
	 */
	FShorePoint LocateShore(const FTerrainCorridor& Corridor, TConstArrayView<FEndBump> Bumps, TConstArrayView<FEndBump> StartBumps,
		float StartX, float EndX, float PX, float Offset)
	{
		FShorePoint Point;
		// HeliAce island-back-coast REQ-2: the island's start (before StartX) ends the same way, mirrored, with its own
		// bumps and a much shorter cap (StartCapShare), so the land stops right behind the lane's start.
		const bool bStart = PX < StartX;
		const float DX = bStart ? StartX - PX : PX - EndX;
		const float CapShare = bStart ? StartCapShare : EndCapShare;
		if (bStart)
		{
			Bumps = StartBumps;
		}
		float SideShore = 0.f;
		if (DX <= 0.f)
		{
			const bool bPlus = Offset >= 0.f;
			Point.Past = FMath::Abs(Offset) - (bPlus ? Corridor.LandPlusY : Corridor.LandMinusY);
			SideShore = bPlus ? Corridor.ShorePlusY : Corridor.ShoreMinusY;
			Point.Beach = FMath::Max(bPlus ? Corridor.BeachWidthPlusY : Corridor.BeachWidthMinusY, MinBeachWidth);
		}
		else
		{
			const float HalfLand = FMath::Max((Corridor.LandPlusY + Corridor.LandMinusY) * 0.5f, 1.f);
			const FVector2D Scaled(DX / CapShare, Offset - (Corridor.LandPlusY - Corridor.LandMinusY) * 0.5f);
			const float Radius = FMath::Max(float(Scaled.Size()), 1.f);
			const float Psi = FMath::Atan2(float(Scaled.Y), float(Scaled.X));
			constexpr float DPsi = 0.001f;
			const float Outline = HalfLand * EndRadius(Bumps, Psi);
			const float OutlineSlope = HalfLand * (EndRadius(Bumps, Psi + DPsi) - EndRadius(Bumps, Psi - DPsi)) / (2.f * DPsi);
			// Gradient of Radius - Outline(Psi), back in unscaled X.
			const FVector2D Gradient((Scaled.X / Radius + OutlineSlope * Scaled.Y / FMath::Square(Radius)) / CapShare,
				Scaled.Y / Radius - OutlineSlope * Scaled.X / FMath::Square(Radius));
			Point.Past = (Radius - Outline) / FMath::Max(float(Gradient.Size()), 0.1f);
			const float PlusShare = 0.5f + 0.5f * float(Scaled.Y) / Radius;
			Point.Cap = FMath::SmoothStep(0.f, 1.f, DX / (HalfLand * CapShare));
			SideShore = FMath::Lerp(Corridor.ShoreMinusY, Corridor.ShorePlusY, PlusShare);
			Point.Beach = FMath::Max3(FMath::Lerp(Corridor.BeachWidthMinusY, Corridor.BeachWidthPlusY, PlusShare), (bStart ? StartCapBeachWidth : EndCapBeachWidth) * Point.Cap,
				MinBeachWidth);
		}
		Point.Shore = FMath::Max3(SideShore, Point.Beach / MaxBeachShare, 1.f);
		return Point;
	}

	/** Position across the shore beyond the corridor's land edges: 0 on land, 1 at the seabed (bDefineLandWidth). */
	float ShoreT(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, const FShorePoint& Point, float PX, float PY)
	{
		if (Point.Past <= 0.f)
		{
			return 0.f;
		}
		// Coastline noise only moves the drop within the shore, never into the land.
		const float Coast = FMath::PerlinNoise2D(FVector2D(PX + Params.NoiseOriginX, PY + Params.NoiseOriginY) * (Params.NoiseScale * 3.f) - NoiseOffset) * 0.5f + 0.5f;
		return FMath::Clamp(Point.Past / Point.Shore * (1.f + Params.CoastlineNoise * Coast), 0.f, 1.f);
	}

	/**
	 * Shore height at ShoreT T, from the land height Land: a descent to the beach, then a gentle shelf through the waterline
	 * (from BeachHeight above it to ShelfEndDepth below), then the drop to the seabed.
	 */
	float ShoreHeight(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, const FShorePoint& Point, float T, float Land)
	{
		const float Seabed = Params.WaterLevel - Params.SeaDepth;
		const float Beach = FMath::Clamp(Point.Beach / Point.Shore, 0.f, 0.9f);
		if (Beach <= 0.f)
		{
			return FMath::Lerp(Land, Seabed, FMath::SmoothStep(0.f, 1.f, T));
		}
		const float BeachZ = Params.WaterLevel + Corridor.BeachHeight;
		const float DescentEnd = 1.f - Beach;
		if (T < DescentEnd)
		{
			return FMath::Lerp(Land, BeachZ, FMath::SmoothStep(0.f, 1.f, T / DescentEnd));
		}
		// The shelf: from BeachZ down to the waterline over 35 % of the beach, then on down to ShelfEndDepth over the next
		// 50 %, then the drop to the seabed. HeliAce findings-2026-11-10 T28: the shelf used to end BeachHeight (80 cm)
		// below the water, right where the island water turns opaque (ShoreFadeDepth 80 cm), so the drop's corner showed
		// through the clear shallows as a triangle-shaped edge. Ending the shelf deeper keeps that corner under opaque water.
		// At the island's ends (Point.Cap, HeliAce island-back-coast REQ-8, user 2026-11-30) what the player sees has to be
		// smooth: from the beach top down past the depth where the water turns opaque. There the beach and the shelf become
		// one straight, even slope (the waterline share matches both slopes) over the end's wide beach, ~3 deg (~5 with the
		// coastline noise) across many grid cells. The drop past ShelfEndZ may be steep: it lies under opaque water.
		constexpr float ShelfEndDepth = 250.f;
		const float ShelfEndZ = Params.WaterLevel - FMath::Min(FMath::Max(ShelfEndDepth, Corridor.BeachHeight), Params.SeaDepth);
		constexpr float ShelfShare = 0.85f;
		const float EvenWaterlineShare = ShelfShare * Corridor.BeachHeight / FMath::Max(BeachZ - ShelfEndZ, 1.f);
		const float WaterlineShare = FMath::Lerp(0.35f, EvenWaterlineShare, Point.Cap);
		const float U = (T - DescentEnd) / Beach;
		if (U < WaterlineShare)
		{
			return FMath::Lerp(BeachZ, Params.WaterLevel, U / WaterlineShare);
		}
		return U < ShelfShare
			? FMath::Lerp(Params.WaterLevel, ShelfEndZ, (U - WaterlineShare) / (ShelfShare - WaterlineShare))
			: FMath::Lerp(ShelfEndZ, Seabed, FMath::SmoothStep(0.f, 1.f, (U - ShelfShare) / (1.f - ShelfShare)));
	}

	/** One-sided height cap: at or below Profile + CapClearance on the capped side, blended in by Weight. */
	void ApplySideCap(const FTerrainCorridor& Corridor, float ProfileH, float Offset, float CapDir, float CapLength, float Weight, float& H)
	{
		if (!Corridor.bUseSideCap)
		{
			return;
		}
		const float Along = (Offset - Corridor.CapFromY) * CapDir;
		if (Along > 0.f)
		{
			const float CapWeight = Weight * FalloffWeight(Along, CapLength, Corridor.CapFalloff);
			H = FMath::Lerp(H, FMath::Min(H, ProfileH + Corridor.CapClearance), CapWeight);
		}
	}

	/** bDefineLandWidth: dry land never below the corridor's lowest height; past the edges, down to the seabed. */
	void ApplyLandWidth(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, const FTerrainCorridor& Corridor,
		TConstArrayView<FEndBump> Bumps, TConstArrayView<FEndBump> StartBumps, float Low, float StartX, float EndX, float PX, float PY,
		float Offset, float Weight, float& H)
	{
		const FShorePoint Point = LocateShore(Corridor, Bumps, StartBumps, StartX, EndX, PX, Offset);
		// The island's end slopes down to the lane's lowest height, so it meets the sea on a beach, not a cliff.
		const float Land = FMath::Lerp(FMath::Max(H, Low), Low, Point.Cap);
		const float Shaped = ShoreHeight(Params, Corridor, Point, ShoreT(Params, NoiseOffset, Point, PX, PY), Land);
		H = FMath::Lerp(H, Shaped, Weight);
	}

	/**
	 * Rough cliffs (HeliAce specs/<status>-terrain-cliff-drops REQ-10). Facet slopes allowed down a rough face, and how far
	 * the lip may break (lowered) and the toe pile up (raised): absolute caps and shares of the drop (finding #74: twice
	 * #67's), cut back per cliff so its mean face slope between the edges stays at least CliffMinMeanFaceDeg.
	 */
	constexpr float CliffFacetMinDeg = 35.f;
	constexpr float CliffFacetMaxDeg = 85.f;
	constexpr float CliffLipMaxDrop = 200.f;
	constexpr float CliffLipDropShare = 0.14f;
	constexpr float CliffToeMaxRise = 300.f;
	constexpr float CliffToeRiseShare = 0.18f;
	/** The lane check allows a 55 deg mean face (TerrainRuntime's RoughFaceMinMeanDeg); one degree of headroom. */
	constexpr float CliffMinMeanFaceDeg = 56.f;
	/** The toe mound never drops below this share of its cap, so the face always eases into the low ground. */
	constexpr float CliffToeMinShare = 0.4f;
	/** How far an inner face column's height may move, as a share of the drop per face cell, at roughness 1. */
	constexpr float CliffLedgeJitter = 1.8f;
	/** Wavelength of the shape's variation along the cliff (Y), cm; a per-row random part rides on top. */
	constexpr float CliffNoiseWavelength = 750.f;
	/** Toe columns between the bottom edge and the zone's outer edge, as shares of CliffToeDepth (the apron's breaks). */
	constexpr float CliffToeColumnShares[] = { 0.2f, 0.45f, 0.7f };
	constexpr float CliffRowRandomShare = 0.35f;
	/** Over this height above the water the shaping fades in, cm: the cliff runs into the sea without a ragged seabed. */
	constexpr float CliffWaterFade = 150.f;

	/** A cliff's zone columns and orientation. */
	struct FCliffZoneLayout
	{
		/** Face edge on the high side. */
		float TopX = 0.f;
		/** +1: the ground drops going +X (the low side is at +X). */
		float Dir = 1.f;
		float Drop = 0.f;
		float Run = 1.f;
		uint32 Seed = 0;
		/** Distance of each column from the top edge toward the low side: [lip], top (0), inner..., bottom (Run), [toe]. */
		TArray<float, TInlineAllocator<16>> Us;
		int32 TopIndex = 0;
		int32 BottomIndex = 1;
		/** Zone depth beyond each edge (0 without roughness). */
		float LipDepth = 0.f;
		float ToeDepth = 0.f;

		float ToX(float U) const { return TopX + Dir * U; }
	};

	/**
	 * Inner columns sit evenly down the face, each moved by up to 30% of its cell, fixed per cliff (the grid depends on it):
	 * 3 on a face under 6 m of X, 4 under 12 m, 5 beyond. The lip gets a mid column and the toe CliffToeColumnShares, so
	 * both ease into the flat ground (finding #74).
	 */
	FCliffZoneLayout MakeCliffZoneLayout(const FTerrainCorridor& Corridor, const FTerrainCliff& Cliff)
	{
		FCliffZoneLayout Layout;
		Layout.Run = FMath::Max(Cliff.Run, 1.f);
		Layout.Drop = FMath::Abs(Cliff.Rise);
		Layout.Dir = Cliff.Rise <= 0.f ? 1.f : -1.f;
		Layout.TopX = Layout.Dir > 0.f ? Cliff.StartX : Cliff.EndX();
		Layout.Seed = HashCombine(HashCombine(GetTypeHash(Cliff.StartX), GetTypeHash(Cliff.Run)), GetTypeHash(Cliff.Rise));
		const bool bRough = Corridor.CliffRoughness > 0.f;
		if (bRough && Corridor.CliffLipDepth > 0.f)
		{
			Layout.LipDepth = Corridor.CliffLipDepth;
			Layout.Us.Add(-Corridor.CliffLipDepth);
			Layout.Us.Add(-Corridor.CliffLipDepth * 0.5f);
		}
		Layout.TopIndex = Layout.Us.Add(0.f);
		if (bRough)
		{
			FRandomStream Stream(int32(Layout.Seed));
			const int32 Inner = Layout.Run >= 1200.f ? 5 : Layout.Run >= 600.f ? 4 : 3;
			for (int32 K = 1; K <= Inner; ++K)
			{
				const float Jitter = float(Stream.FRandRange(-0.3, 0.3));
				Layout.Us.Add(Layout.Run * (K + Jitter) / (Inner + 1));
			}
		}
		Layout.BottomIndex = Layout.Us.Add(Layout.Run);
		if (bRough && Corridor.CliffToeDepth > 0.f)
		{
			Layout.ToeDepth = Corridor.CliffToeDepth;
			for (const float Share : CliffToeColumnShares)
			{
				Layout.Us.Add(Layout.Run + Corridor.CliffToeDepth * Share);
			}
			Layout.Us.Add(Layout.Run + Corridor.CliffToeDepth);
		}
		return Layout;
	}

	/** Deterministic value in [-1, 1] per cliff, row and channel. */
	float CliffRowRandom(uint32 Seed, float PY, int32 Channel)
	{
		const uint32 Hash = HashCombine(HashCombine(Seed, GetTypeHash(FMath::RoundToInt(PY))), GetTypeHash(Channel));
		return float(Hash & 0xFFFF) / 65535.f * 2.f - 1.f;
	}

	/** Smooth along Y with a per-row random part, roughly in [-1, 1]. */
	float CliffNoise(uint32 Seed, float PY, int32 Channel)
	{
		const float Phase = float(Seed % 8192u) * 0.731f + Channel * 17.3f;
		const float Smooth = FMath::PerlinNoise1D(PY / CliffNoiseWavelength + Phase);
		return FMath::Clamp((1.f - CliffRowRandomShare) * Smooth + CliffRowRandomShare * CliffRowRandom(Seed, PY, Channel), -1.f, 1.f);
	}

	// Far-row cliff merge (HeliAce specs/<status>-findings-2026-11-10/<status>-far-row-cliff-merge, user 2026-11-10 D1/D2):
	// on the far side (-Y from the lane, away from the camera) the cliff stays whole for FarCliffNearBand past the lane
	// edge, then over FarCliffBlend its face widens to at most FarCliffSlopeDeg and its centre line wanders by up to
	// FarCliffWander along X, so the step melts into the hills instead of running on as a wall. The camera side and the
	// lane keep the exact cliff.
	constexpr float FarCliffNearBand = 2000.f;
	constexpr float FarCliffBlend = 4000.f;
	constexpr float FarCliffSlopeDeg = 35.f;
	constexpr float FarCliffWander = 1000.f;
	constexpr float FarCliffWanderWavelength = 6000.f;

	/** 0 on the camera side and within the near band, easing to 1 over FarCliffBlend on the far side. */
	float FarCliffBlendWeight(const FTerrainCorridor& Corridor, float PY)
	{
		const float Past = (Corridor.CenterY - PY) - Corridor.HalfWidth - FarCliffNearBand;
		return Past <= 0.f ? 0.f : FMath::SmoothStep(0.f, FarCliffBlend, Past);
	}

	/** The cliffs' summed step at PX on a far row with blend weight W (> 0): wider, eased, wandering faces. */
	float FarCliffStepAt(const FTerrainCorridor& Corridor, float PX, float PY, float W)
	{
		const float FarSlope = FMath::Tan(FMath::DegreesToRadians(FarCliffSlopeDeg));
		float Sum = 0.f;
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			const float Run = FMath::Max(Cliff.Run, 1.f);
			// Smoothstep's steepest point is 1.5x its mean slope: widen by 1.5 so the steepest part is FarCliffSlopeDeg.
			const float RunW = FMath::Lerp(Run, FMath::Max(Run, 1.5f * FMath::Abs(Cliff.Rise) / FarSlope), W);
			const float Phase = float(GetTypeHash(FMath::RoundToInt(Cliff.StartX)) % 4096u) * 0.613f;
			const float Centre = Cliff.StartX + Run * 0.5f + W * FarCliffWander * FMath::PerlinNoise1D(PY / FarCliffWanderWavelength + Phase);
			const float T = FMath::Clamp((PX - (Centre - RunW * 0.5f)) / RunW, 0.f, 1.f);
			Sum += Cliff.Rise * FMath::Lerp(T, FMath::SmoothStep(0.f, 1.f, T), W);
		}
		return Sum;
	}

	/**
	 * Shapes every cliff's zone on every row: the top edge breaks (lowered 0..LipMax), the bottom edge piles up (raised
	 * 0..ToeMax), and the inner face columns move up and down so the face has ledges and steeper steps, every facet between
	 * CliffFacetMinDeg and CliffFacetMaxDeg. The lip's mid column and the toe columns follow the edges on an eased curve,
	 * (1 - t)^2 from the edge (t = 0) to the zone's outer column (t = 1), so the face meets the flat ground through a
	 * gradual concave apron instead of a crease. The zone's outer columns stay, so the drop across the zone stays the cliff's
	 * Rise and the ground outside it is untouched. Works on the heights as built (a change against the straight face), so
	 * the relief beside the lane rides along.
	 */
	void ApplyCliffRoughness(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, const FTerrainCorridor& Corridor, TArray<float>& Heights)
	{
		const float Roughness = FMath::Clamp(Corridor.CliffRoughness, 0.f, 1.f);
		if (Roughness <= 0.f)
		{
			return;
		}
		const float FacetMin = FMath::Tan(FMath::DegreesToRadians(CliffFacetMinDeg));
		const float FacetMax = FMath::Tan(FMath::DegreesToRadians(CliffFacetMaxDeg));
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			const FCliffZoneLayout Layout = MakeCliffZoneLayout(Corridor, Cliff);
			if (Layout.Drop <= 1.f)
			{
				continue;
			}
			TArray<int32, TInlineAllocator<16>> Columns;
			for (const float U : Layout.Us)
			{
				Columns.Add(Grid.FindColumn(Layout.ToX(U), Params.SizeX));
			}
			if (Columns.Contains(INDEX_NONE))
			{
				continue;
			}

			float LipMax = Roughness * FMath::Min(CliffLipMaxDrop, CliffLipDropShare * Layout.Drop);
			float ToeMax = Roughness * FMath::Min(CliffToeMaxRise, CliffToeRiseShare * Layout.Drop);
			// Lip + toe take that much off the face's change between its edges; keep its mean slope >= CliffMinMeanFaceDeg.
			const float FaceRoom = FMath::Max(0.f, Layout.Drop - FMath::Tan(FMath::DegreesToRadians(CliffMinMeanFaceDeg)) * Layout.Run);
			if (LipMax + ToeMax > FaceRoom)
			{
				const float Cut = FaceRoom / (LipMax + ToeMax);
				LipMax *= Cut;
				ToeMax *= Cut;
			}
			const int32 Top = Layout.TopIndex;
			const int32 Bottom = Layout.BottomIndex;
			// Height down from the top edge as a share of the drop, per column from Top to Bottom.
			TArray<float, TInlineAllocator<8>> S;
			TArray<float, TInlineAllocator<8>> Lo;
			TArray<float, TInlineAllocator<8>> Hi;
			S.SetNum(Bottom - Top + 1);
			Lo.SetNum(S.Num());
			Hi.SetNum(S.Num());

			for (int32 Y = 0; Y < Grid.NumY; ++Y)
			{
				const float PY = Grid.RowY(Y, Params.SizeY);
				float* Row = Heights.GetData() + Y * Grid.NumX;
				// Shaped in proportion to the drop this row really has: toward the banks the corridor blends into the island's
				// sides and the cliff shrinks, and the full drop's ledges would dig pits and raise spikes there.
				const float RowDrop = Row[Columns[Top]] - Row[Columns[Bottom]];
				// The far rows' widened face (FarCliffStepAt) isn't a cliff any more: the rough shaping fades out with it.
				const float Weight = FMath::Clamp((FMath::Min(Row[Columns[0]], Row[Columns.Last()]) - Params.WaterLevel) / CliffWaterFade, 0.f, 1.f)
					* FMath::Clamp(RowDrop / Layout.Drop, 0.f, 1.f) * (1.f - FarCliffBlendWeight(Corridor, PY));
				if (Weight <= 0.f)
				{
					continue;
				}

				const float Lip = LipMax * (0.5f + 0.5f * CliffNoise(Layout.Seed, PY, 0));
				const float Toe = ToeMax * (CliffToeMinShare + (1.f - CliffToeMinShare) * (0.5f + 0.5f * CliffNoise(Layout.Seed, PY, 1)));
				const int32 Last = S.Num() - 1;
				S[0] = Lip / Layout.Drop;
				S[Last] = 1.f - Toe / Layout.Drop;
				for (int32 K = 1; K < Last; ++K)
				{
					const float Cell = (Layout.Us[Top + K + 1] - Layout.Us[Top + K - 1]) * 0.5f / Layout.Run;
					S[K] = Layout.Us[Top + K] / Layout.Run + Roughness * CliffLedgeJitter * Cell * CliffNoise(Layout.Seed, PY, 2 + K);
				}

				// Steps between neighbours, clamped to the facet slopes, then the remainder spread over the slack so the
				// steps still add up to the drop between the edges.
				float Sum = 0.f;
				float LoSum = 0.f;
				float HiSum = 0.f;
				for (int32 K = 1; K <= Last; ++K)
				{
					const float Width = Layout.Us[Top + K] - Layout.Us[Top + K - 1];
					Lo[K] = FacetMin * Width / Layout.Drop;
					Hi[K] = FacetMax * Width / Layout.Drop;
					LoSum += Lo[K];
					HiSum += Hi[K];
				}
				const float Target = FMath::Clamp(S[Last] - S[0], LoSum, HiSum);
				TArray<float, TInlineAllocator<8>> Step;
				Step.SetNum(S.Num());
				for (int32 K = 1; K <= Last; ++K)
				{
					Step[K] = FMath::Clamp(S[K] - S[K - 1], Lo[K], Hi[K]);
					Sum += Step[K];
				}
				const float Rest = Target - Sum;
				float Slack = 0.f;
				for (int32 K = 1; K <= Last; ++K)
				{
					Slack += Rest > 0.f ? Hi[K] - Step[K] : Step[K] - Lo[K];
				}
				for (int32 K = 1; K <= Last; ++K)
				{
					const float Room = Rest > 0.f ? Hi[K] - Step[K] : Step[K] - Lo[K];
					Step[K] += Slack > UE_KINDA_SMALL_NUMBER ? Rest * Room / Slack : 0.f;
				}
				for (int32 K = 1; K <= Last; ++K)
				{
					S[K] = S[K - 1] + Step[K];
				}

				for (int32 K = 0; K <= Last; ++K)
				{
					const float Straight = Layout.Us[Top + K] / Layout.Run;
					Row[Columns[Top + K]] += Weight * Layout.Drop * (Straight - S[K]);
				}
				// The apron: lip mid column lowered, toe columns raised, easing to 0 at the zone's outer columns.
				const float LipDrop = Layout.Drop * S[0];
				const float ToeRise = Layout.Drop * (1.f - S[Last]);
				for (int32 C = 1; C < Top; ++C)
				{
					const float T = -Layout.Us[C] / FMath::Max(Layout.LipDepth, 1.f);
					Row[Columns[C]] -= Weight * LipDrop * FMath::Square(1.f - T);
				}
				for (int32 C = Bottom + 1; C < Columns.Num() - 1; ++C)
				{
					const float T = (Layout.Us[C] - Layout.Run) / FMath::Max(Layout.ToeDepth, 1.f);
					Row[Columns[C]] += Weight * ToeRise * FMath::Square(1.f - T);
				}
			}
		}
	}

	void ApplyCorridor(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, const FTerrainGrid& Grid,
		const FTerrainCorridor& Corridor, TArray<float>& Heights)
	{
		TArray<float> Profile;
		TArray<float> Smooth;
		BuildCorridorProfile(Params, NoiseOffset, Grid, Corridor, Profile, &Smooth);
		const bool bFarCliffMerge = !Corridor.Cliffs.IsEmpty();
		TArray<float> RowProfile;

		const float HalfY = Params.SizeY * 0.5f;
		const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
		const float EndX = FMath::Max(Corridor.StartX, Corridor.EndX);
		const float Low = Params.WaterLevel + FMath::Min(Corridor.MinHeight, Corridor.MaxHeight);

		const float CapDir = Corridor.CapToY >= Corridor.CapFromY ? 1.f : -1.f;
		const float CapLength = FMath::Abs(Corridor.CapToY - Corridor.CapFromY);
		const bool bFollow = Corridor.BankMode == ETerrainCorridorBankMode::FollowProfile;
		const bool bLandWidth = Corridor.bDefineLandWidth && Params.Type == ETerrainType::Island;
		const FEndBumps EndBumps = bLandWidth ? MakeEndBumps(Params.Seed) : FEndBumps();
		// The island's start gets its own seeded outline (HeliAce island-back-coast REQ-2), not a mirror of the end's.
		const FEndBumps StartBumps = bLandWidth ? MakeStartBumps(Params.Seed) : FEndBumps();
		const float StartCapBase = bLandWidth ? FTerrainHeightField::IslandStartCapEndX(Corridor, Params.Seed) : StartX;
		TArray<float> Column;

		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			const float PX = Grid.ColumnX(X, Params.SizeX);
			const float OutsideX = FMath::Max3(StartX - PX, PX - EndX, 0.f);
			// A land-width corridor shapes its island's ends itself (LocateShore), so it stays in full force past EndX and,
			// since HeliAce island-back-coast, before StartX.
			const float WeightX = bLandWidth && (PX > EndX || PX < StartX) ? 1.f : FalloffWeight(OutsideX, 0.f, Corridor.Falloff);
			if (WeightX <= 0.f)
			{
				continue;
			}

			// The profile per row: the lane's own, or on far rows the smooth part plus the widened steps.
			RowProfile.SetNumUninitialized(Grid.NumY);
			for (int32 Y = 0; Y < Grid.NumY; ++Y)
			{
				const float PY = Grid.RowY(Y, HalfY * 2.f);
				const float W = bFarCliffMerge ? FarCliffBlendWeight(Corridor, PY) : 0.f;
				RowProfile[Y] = W > 0.f ? Smooth[X] + FarCliffStepAt(Corridor, PX, PY, W) : Profile[X];
			}

			if (bFollow)
			{
				// FollowProfile: the strip's profile plus the terrain's relief (against its own centre line, unmasked),
				// eased in from the strip edge.
				const float RawCentre = FTerrainHeightField::SampleBase(Params, NoiseOffset, PX, Corridor.CenterY, false);
				Column.SetNumUninitialized(Grid.NumY);
				for (int32 Y = 0; Y < Grid.NumY; ++Y)
				{
					const float PY = Grid.RowY(Y, HalfY * 2.f);
					const float Offset = PY - Corridor.CenterY;
					const float Past = FMath::Abs(Offset) - Corridor.HalfWidth;
					Column[Y] = RowProfile[Y];
					if (Past > 0.f)
					{
						const float Ramp = Corridor.BankRamp > 0.f ? FMath::SmoothStep(0.f, 1.f, Past / Corridor.BankRamp) : 1.f;
						const float Scale = Offset >= 0.f ? Corridor.BankScalePlus : Corridor.BankScaleMinus;
						Column[Y] += Ramp * Scale * (FTerrainHeightField::SampleBase(Params, NoiseOffset, PX, PY, false) - RawCentre);
					}
				}
				if (Corridor.BankEdgeSlopeDeg > 0.f)
				{
					LimitBankSlope(Corridor, Grid, HalfY, Column);
				}
			}

			for (int32 Y = 0; Y < Grid.NumY; ++Y)
			{
				const float PY = Grid.RowY(Y, HalfY * 2.f);
				const float Offset = PY - Corridor.CenterY;
				float& H = Heights[Y * Grid.NumX + X];

				if (!bFollow)
				{
					// BlendToRaw: unchanged from before banks existed, so existing presets keep their heights.
					const float Weight = WeightX * FalloffWeight(FMath::Abs(Offset), Corridor.HalfWidth, Corridor.Falloff);
					H = FMath::Lerp(H, RowProfile[Y], Weight);
					ApplySideCap(Corridor, RowProfile[Y], Offset, CapDir, CapLength, WeightX, H);
					if (bLandWidth)
					{
						ApplyLandWidth(Params, NoiseOffset, Corridor, EndBumps, StartBumps, Low, StartCapBase, EndX, PX, PY, Offset, WeightX, H);
					}
					continue;
				}

				float Shaped = Column[Y];
				ApplySideCap(Corridor, RowProfile[Y], Offset, CapDir, CapLength, 1.f, Shaped);
				if (bLandWidth)
				{
					ApplyLandWidth(Params, NoiseOffset, Corridor, EndBumps, StartBumps, Low, StartCapBase, EndX, PX, PY, Offset, 1.f, Shaped);
				}
				H = FMath::Lerp(H, Shaped, WeightX);
			}
		}
	}
}

FTerrainGrid FTerrainGrid::Make(float SizeX, float SizeY, float CellSizeX, float CellSizeY, float FineLength, float FineCellSizeX)
{
	FTerrainGrid Grid;
	Grid.NumX = FMath::Max(2, FMath::CeilToInt(SizeX / FMath::Max(CellSizeX, 1.f)) + 1);
	Grid.NumY = FMath::Max(2, FMath::CeilToInt(SizeY / FMath::Max(CellSizeY, 1.f)) + 1);
	Grid.StepX = SizeX / (Grid.NumX - 1);
	Grid.StepY = SizeY / (Grid.NumY - 1);

	if (FineLength > 0.f && FineCellSizeX > 0.f && FineCellSizeX < Grid.StepX)
	{
		const int32 FineFrom = FMath::Clamp(FMath::CeilToInt((SizeX - FineLength) / Grid.StepX - UE_KINDA_SMALL_NUMBER), 0, Grid.NumX - 2);
		const float Remaining = SizeX - FineFrom * Grid.StepX;
		const int32 FineCells = FMath::Max(1, FMath::CeilToInt(Remaining / FineCellSizeX));
		Grid.FineFrom = FineFrom;
		Grid.FineStepX = Remaining / FineCells;
		Grid.NumX = FineFrom + FineCells + 1;
	}
	return Grid;
}

void FTerrainGrid::InsertColumns(TConstArrayView<float> LocalXs, float SizeX, float MinGap, TConstArrayView<FVector2D> ClearSpans)
{
	const float HalfX = SizeX * 0.5f;
	TArray<float> Added;
	for (const float LocalX : LocalXs)
	{
		const float FromStart = LocalX + HalfX;
		if (FromStart > 0.f && FromStart < SizeX)
		{
			Added.Add(FromStart);
		}
	}
	if (Added.IsEmpty() || NumX < 2)
	{
		return;
	}
	Added.Sort();

	const float FineStart = HasFineEnd() ? ColumnX(FineFrom, SizeX) + HalfX : TNumericLimits<float>::Max();
	TArray<float> Result;
	Result.Reserve(NumX + Added.Num());
	for (int32 X = 0; X < NumX; ++X)
	{
		const float FromStart = ColumnX(X, SizeX) + HalfX;
		bool bKeep = true;
		for (int32 Index = 0; Index < Added.Num() && bKeep; ++Index)
		{
			const bool bNear = FMath::Abs(FromStart - Added[Index]) < MinGap;
			const bool bInsideCell = ClearSpans.IsEmpty() && Index % 2 == 0 && Added.IsValidIndex(Index + 1)
				&& FromStart > Added[Index] && FromStart < Added[Index + 1];
			bKeep = !bNear && !bInsideCell;
		}
		for (const FVector2D& Span : ClearSpans)
		{
			bKeep = bKeep && !(FromStart > Span.X + HalfX && FromStart < Span.Y + HalfX);
		}
		// The mesh edges always stay.
		if (bKeep || X == 0 || X == NumX - 1)
		{
			Result.Add(FromStart);
		}
	}
	Result.Append(Added);
	Result.Sort();
	Columns.Reset(Result.Num());
	for (const float FromStart : Result)
	{
		if (Columns.IsEmpty() || FromStart - Columns.Last() > 0.01f)
		{
			Columns.Add(FromStart);
		}
	}
	NumX = Columns.Num();
	if (FineFrom != INDEX_NONE)
	{
		FineFrom = FMath::Min(Algo::LowerBound(Columns, FineStart - 0.01f), NumX - 1);
	}
}

int32 FTerrainGrid::FindColumn(float LocalX, float SizeX, float Tolerance) const
{
	const int32 X = FMath::RoundToInt(ColumnAt(LocalX, SizeX));
	return X >= 0 && X < NumX && FMath::Abs(ColumnX(X, SizeX) - LocalX) <= Tolerance ? X : INDEX_NONE;
}

float FTerrainGrid::ColumnX(int32 X, float SizeX) const
{
	const float HalfX = SizeX * 0.5f;
	if (!Columns.IsEmpty())
	{
		return -HalfX + Columns[X];
	}
	return HasFineEnd() && X > FineFrom ? -HalfX + FineFrom * StepX + (X - FineFrom) * FineStepX : -HalfX + X * StepX;
}

float FTerrainGrid::RowAt(float LocalY, float SizeY) const
{
	const float FromStart = LocalY + SizeY * 0.5f;
	if (!Rows.IsEmpty())
	{
		const int32 Y0 = FMath::Clamp(Algo::UpperBound(Rows, FromStart) - 1, 0, NumY - 2);
		const float Step = Rows[Y0 + 1] - Rows[Y0];
		return FMath::Clamp(Y0 + (FromStart - Rows[Y0]) / FMath::Max(Step, UE_KINDA_SMALL_NUMBER), 0.f, float(NumY - 1));
	}
	return FMath::Clamp(FromStart / StepY, 0.f, float(NumY - 1));
}

void FTerrainGrid::ThinRows(float FineFromY, float FineToY, int32 Every, float SizeY, TConstArrayView<float> KeepYs)
{
	if (Every <= 1 || NumY < 3 || !Rows.IsEmpty())
	{
		return;
	}
	const float HalfY = SizeY * 0.5f;
	TArray<float> Kept;
	for (int32 Y = 0; Y < NumY; ++Y)
	{
		const float PY = -HalfY + Y * StepY;
		const bool bFine = PY >= FineFromY - StepY - UE_KINDA_SMALL_NUMBER && PY <= FineToY + StepY + UE_KINDA_SMALL_NUMBER;
		const bool bKeep = Algo::AnyOf(KeepYs, [PY, this](float KeepY) { return FMath::Abs(PY - KeepY) <= StepY * 0.5f; });
		if (bFine || bKeep || Y % Every == 0 || Y == NumY - 1)
		{
			Kept.Add(Y * StepY);
		}
	}
	if (Kept.Num() < NumY)
	{
		Rows = MoveTemp(Kept);
		NumY = Rows.Num();
	}
}

float FTerrainGrid::ColumnAt(float LocalX, float SizeX) const
{
	const float FromStart = LocalX + SizeX * 0.5f;
	if (!Columns.IsEmpty())
	{
		const int32 X0 = FMath::Clamp(Algo::UpperBound(Columns, FromStart) - 1, 0, NumX - 2);
		const float Step = Columns[X0 + 1] - Columns[X0];
		return FMath::Clamp(X0 + (FromStart - Columns[X0]) / FMath::Max(Step, UE_KINDA_SMALL_NUMBER), 0.f, float(NumX - 1));
	}
	const float Column = HasFineEnd() && FromStart > FineFrom * StepX
		? FineFrom + (FromStart - FineFrom * StepX) / FineStepX
		: FromStart / StepX;
	return FMath::Clamp(Column, 0.f, float(NumX - 1));
}

FVector2D FTerrainHeightField::MakeNoiseOffset(int32 Seed)
{
	// The original code drew both inside one FVector2D(...) call. MSVC evaluates those arguments right to left,
	// so the first draw went to Y. Spelled out here so existing seeds keep their shape and every compiler agrees.
	FRandomStream Stream(Seed);
	// Kept in double: FRandRange returns double, and rounding it to float shifts every height slightly.
	const double OffsetY = Stream.FRandRange(-1000.f, 1000.f);
	const double OffsetX = Stream.FRandRange(-1000.f, 1000.f);
	return FVector2D(OffsetX, OffsetY);
}

float FTerrainHeightField::SampleBase(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, float X, float Y, bool bApplyMask)
{
	// Fractal Brownian motion: sum of Perlin octaves -> smooth rolling hills.
	float Amplitude = 1.f;
	float Frequency = Params.NoiseScale;
	float Sum = 0.f;
	float Norm = 0.f;
	// Ridged fBm from the same octaves: (1 - |noise|)^2, each octave weighted by the one before, so detail gathers on ridges.
	float RidgeSum = 0.f;
	float RidgePrev = 1.f;
	const bool bRidges = Params.RidgeWeight > 0.f;
	for (int32 Octave = 0; Octave < Params.Octaves; ++Octave)
	{
		const float Noise = FMath::PerlinNoise2D(FVector2D(X + Params.NoiseOriginX, Y + Params.NoiseOriginY) * Frequency + NoiseOffset);
		Sum += Amplitude * Noise;
		if (bRidges)
		{
			const float Ridge = FMath::Square(1.f - FMath::Abs(Noise)) * RidgePrev;
			RidgeSum += Amplitude * Ridge;
			RidgePrev = FMath::Clamp(Ridge * 2.f, 0.f, 1.f);
		}
		Norm += Amplitude;
		Amplitude *= Params.Persistence;
		Frequency *= Params.Lacunarity;
	}
	// Perlin output rarely reaches +-1, so stretch it a bit before mapping to [0,1].
	float H = FMath::Clamp((Sum / Norm) * 0.7f + 0.5f, 0.f, 1.f);
	if (bRidges)
	{
		// Ridges and peaks on the high ground only; the low ground stays rolling.
		const float Blend = FMath::Clamp(Params.RidgeWeight, 0.f, 1.f) * FMath::SmoothStep(Params.RidgeStart, 1.f, H);
		H = FMath::Lerp(H, FMath::Clamp(RidgeSum / Norm, 0.f, 1.f), Blend);
	}
	H = FMath::Pow(H, Params.Flatness);

	// Inland ground never goes below WaterLevel + MinLandHeight (negative = shallow ponds / dry valleys).
	const float LandZ = Params.WaterLevel + Params.MinLandHeight + H * (Params.MaxHeight - Params.MinLandHeight);
	if (!bApplyMask)
	{
		return LandZ;
	}

	// Island mask: 0 at the border (under water), 1 in the interior.
	const float HalfX = Params.SizeX * 0.5f;
	const float HalfY = Params.SizeY * 0.5f;
	const float EdgeX = (HalfX - FMath::Abs(X)) / (HalfX * Params.ShoreWidth);
	const float EdgeY = (HalfY - FMath::Abs(Y)) / (HalfY * Params.ShoreWidth);
	float Edge = FMath::Min(EdgeX, EdgeY);

	// Only ever pushes the shore inward, so the mesh border always stays under water.
	const float Coast = FMath::PerlinNoise2D(FVector2D(X + Params.NoiseOriginX, Y + Params.NoiseOriginY) * (Params.NoiseScale * 3.f) - NoiseOffset);
	Edge -= Params.CoastlineNoise * (Coast * 0.5f + 0.5f);

	const float Mask = FMath::SmoothStep(0.f, 1.f, Edge);
	return FMath::Lerp(Params.WaterLevel - Params.SeaDepth, LandZ, Mask);
}

void FTerrainHeightField::Build(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, TArray<float>& OutHeights)
{
	OutHeights.Reset();
	if (Params.Type == ETerrainType::WaterOnly || Grid.NumX < 2 || Grid.NumY < 2)
	{
		return;
	}

	const FVector2D NoiseOffset = MakeNoiseOffset(Params.Seed);
	const bool bApplyMask = Params.Type == ETerrainType::Island;

	OutHeights.SetNumUninitialized(Grid.NumX * Grid.NumY);
	for (int32 Y = 0; Y < Grid.NumY; ++Y)
	{
		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			OutHeights[Y * Grid.NumX + X] = SampleBase(Params, NoiseOffset, Grid.ColumnX(X, Params.SizeX), Grid.RowY(Y, Params.SizeY), bApplyMask);
		}
	}

	for (const FTerrainCorridor& Corridor : Params.Corridors)
	{
		ApplyCorridor(Params, NoiseOffset, Grid, Corridor, OutHeights);
	}
	// After every corridor: the cliffs are shaped on the final ground, shore included.
	for (const FTerrainCorridor& Corridor : Params.Corridors)
	{
		ApplyCliffRoughness(Params, Grid, Corridor, OutHeights);
	}
}

void FTerrainHeightField::ComputeOcclusion(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeX, float SizeY, float Radius, float Depth,
	TArray<float>& OutOcclusion)
{
	OutOcclusion.Init(0.f, Heights.Num());
	if (Radius <= 0.f || Depth <= 0.f || Grid.NumX < 2 || Grid.NumY < 2 || Heights.Num() != Grid.NumX * Grid.NumY)
	{
		return;
	}

	constexpr int32 NumDirections = 8;
	FVector2D Offsets[NumDirections * 2];
	for (int32 Dir = 0; Dir < NumDirections; ++Dir)
	{
		const float Angle = 2.f * PI * Dir / NumDirections;
		const FVector2D Unit(FMath::Cos(Angle), FMath::Sin(Angle));
		Offsets[Dir * 2] = Unit * Radius;
		Offsets[Dir * 2 + 1] = Unit * (Radius * 0.5f);
	}

	// A sample's fractional column depends only on its vertex column and offset, so it is looked up once per column,
	// not once per vertex: on a grid with cliff columns ColumnAt is a binary search (lane-ground-dressing T24).
	constexpr int32 NumOffsets = UE_ARRAY_COUNT(Offsets);
	TArray<float> SampleColumns;
	SampleColumns.SetNumUninitialized(Grid.NumX * NumOffsets);
	for (int32 X = 0; X < Grid.NumX; ++X)
	{
		const float ColumnX = Grid.ColumnX(X, SizeX);
		for (int32 Sample = 0; Sample < NumOffsets; ++Sample)
		{
			SampleColumns[X * NumOffsets + Sample] = Grid.ColumnAt(ColumnX + Offsets[Sample].X, SizeX);
		}
	}

	for (int32 Y = 0; Y < Grid.NumY; ++Y)
	{
		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			const float PY = Grid.RowY(Y, SizeY);
			float Sum = 0.f;
			// Samples past the edge clamp to it (SampleGrid), so borders read as open, never as enclosed.
			for (int32 Sample = 0; Sample < NumOffsets; ++Sample)
			{
				Sum += SampleGridAtColumn(Heights, Grid, SizeY, SampleColumns[X * NumOffsets + Sample], PY + Offsets[Sample].Y);
			}
			const int32 Index = Y * Grid.NumX + X;
			OutOcclusion[Index] = FMath::Clamp((Sum / UE_ARRAY_COUNT(Offsets) - Heights[Index]) / Depth, 0.f, 1.f);
		}
	}
}

TArray<float> FTerrainHeightField::CliffColumnXs(TConstArrayView<FTerrainCorridor> Corridors)
{
	TArray<float> Xs;
	for (const FTerrainCorridor& Corridor : Corridors)
	{
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			if (Corridor.CliffRoughness <= 0.f)
			{
				// Exactly the face edges, in the (start, end) pairs InsertColumns expects without spans.
				Xs.Add(Cliff.StartX);
				Xs.Add(Cliff.EndX());
				continue;
			}
			const FCliffZoneLayout Layout = MakeCliffZoneLayout(Corridor, Cliff);
			for (const float U : Layout.Us)
			{
				Xs.Add(Layout.ToX(U));
			}
		}
	}
	return Xs;
}

float FTerrainHeightField::FarCliffBlend(const FTerrainCorridor& Corridor, float PY)
{
	return Corridor.Cliffs.IsEmpty() ? 0.f : FarCliffBlendWeight(Corridor, PY);
}

float FTerrainHeightField::FarCliffStep(const FTerrainCorridor& Corridor, float PX, float PY)
{
	const float W = FarCliffBlend(Corridor, PY);
	return W > 0.f ? FarCliffStepAt(Corridor, PX, PY, W) : 0.f;
}

void FTerrainHeightField::CliffZoneRockRamp(const FTerrainCorridor& Corridor, const FTerrainCliff& Cliff, TArray<float>& OutXs, TArray<float>& OutRamp)
{
	OutXs.Reset();
	OutRamp.Reset();
	if (Corridor.CliffRoughness <= 0.f)
	{
		return;
	}
	const FCliffZoneLayout Layout = MakeCliffZoneLayout(Corridor, Cliff);
	for (int32 C = 0; C < Layout.Us.Num(); ++C)
	{
		const float U = Layout.Us[C];
		// Distance into the flat ground past the nearer edge, as a share of that side's depth: 0 on the face, 1 at the outer column.
		const float T = C < Layout.TopIndex ? -U / FMath::Max(Layout.LipDepth, 1.f)
			: C > Layout.BottomIndex ? (U - Layout.Run) / FMath::Max(Layout.ToeDepth, 1.f) : 0.f;
		OutXs.Add(Layout.ToX(U));
		OutRamp.Add(FMath::SmoothStep(0.f, 1.f, 1.f - FMath::Clamp(T, 0.f, 1.f)));
	}
}

TArray<FVector2D> FTerrainHeightField::CliffZoneSpans(TConstArrayView<FTerrainCorridor> Corridors)
{
	TArray<FVector2D> Spans;
	for (const FTerrainCorridor& Corridor : Corridors)
	{
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			Spans.Add(CliffZone(Corridor, Cliff));
		}
	}
	return Spans;
}

FVector2D FTerrainHeightField::CliffZone(const FTerrainCorridor& Corridor, const FTerrainCliff& Cliff)
{
	if (Corridor.CliffRoughness <= 0.f)
	{
		return FVector2D(Cliff.StartX, Cliff.EndX());
	}
	const FCliffZoneLayout Layout = MakeCliffZoneLayout(Corridor, Cliff);
	const float A = Layout.ToX(Layout.Us[0]);
	const float B = Layout.ToX(Layout.Us.Last());
	return FVector2D(FMath::Min(A, B), FMath::Max(A, B));
}

float FTerrainHeightField::IslandStartCapEndX(const FTerrainCorridor& Corridor, int32 Seed)
{
	// Far enough ahead of StartX that the rounded outline (bumps included) meets the centre line (Offset 0) at StartX.
	const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
	const FEndBumps StartBumps = MakeStartBumps(Seed);
	const float HalfLand = FMath::Max((Corridor.LandPlusY + Corridor.LandMinusY) * 0.5f, 1.f);
	const float LaneY = -(Corridor.LandPlusY - Corridor.LandMinusY) * 0.5f;
	float Psi = 0.f;
	float Radius = 1.f;
	for (int32 Iteration = 0; Iteration < 6; ++Iteration)
	{
		Radius = EndRadius(StartBumps, Psi);
		Psi = FMath::Asin(FMath::Clamp(LaneY / (HalfLand * Radius), -1.f, 1.f));
	}
	return StartX + HalfLand * Radius * FMath::Cos(Psi) * StartCapShare;
}

float FTerrainHeightField::PathWeight(const FTerrainCorridor& Corridor, float HalfWidth, float LocalX, float LocalY)
{
	if (HalfWidth <= 0.f)
	{
		return 0.f;
	}
	const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
	const float EndX = FMath::Max(Corridor.StartX, Corridor.EndX);
	const float WeightX = FalloffWeight(FMath::Max3(StartX - LocalX, LocalX - EndX, 0.f), 0.f, Corridor.Falloff);
	return WeightX * FMath::Clamp(1.f - FMath::Abs(LocalY - Corridor.CenterY) / HalfWidth, 0.f, 1.f);
}

void FTerrainHeightField::AddContactDarkening(const FTerrainGrid& Grid, float SizeX, float SizeY, const FVector2D& Center, float Radius, float Strength,
	TArray<float>& InOutDarkness)
{
	if (Radius <= 0.f || Strength <= 0.f || Grid.NumX < 2 || Grid.NumY < 2 || InOutDarkness.Num() != Grid.NumX * Grid.NumY)
	{
		return;
	}

	const int32 X0 = FMath::Clamp(FMath::FloorToInt(Grid.ColumnAt(Center.X - Radius, SizeX)), 0, Grid.NumX - 1);
	const int32 X1 = FMath::Clamp(FMath::CeilToInt(Grid.ColumnAt(Center.X + Radius, SizeX)), 0, Grid.NumX - 1);
	const int32 Y0 = FMath::Clamp(FMath::FloorToInt(Grid.RowAt(Center.Y - Radius, SizeY)), 0, Grid.NumY - 1);
	const int32 Y1 = FMath::Clamp(FMath::CeilToInt(Grid.RowAt(Center.Y + Radius, SizeY)), 0, Grid.NumY - 1);
	for (int32 Y = Y0; Y <= Y1; ++Y)
	{
		for (int32 X = X0; X <= X1; ++X)
		{
			const float Dist = FVector2D::Distance(Center, FVector2D(Grid.ColumnX(X, SizeX), Grid.RowY(Y, SizeY)));
			if (Dist < Radius)
			{
				float& Darkness = InOutDarkness[Y * Grid.NumX + X];
				Darkness = FMath::Max(Darkness, Strength * FMath::Square(1.f - Dist / Radius));
			}
		}
	}
}

float FTerrainHeightField::SampleGrid(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeX, float SizeY, float LocalX, float LocalY)
{
	if (Grid.NumX < 2 || Grid.NumY < 2 || Heights.Num() != Grid.NumX * Grid.NumY)
	{
		return 0.f;
	}

	return SampleGridAtColumn(Heights, Grid, SizeY, Grid.ColumnAt(LocalX, SizeX), LocalY);
}

float FTerrainHeightField::SampleGridAtColumn(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeY, float FX, float LocalY)
{
	const float FY = Grid.RowAt(LocalY, SizeY);
	const int32 X0 = FMath::Min(FMath::FloorToInt(FX), Grid.NumX - 2);
	const int32 Y0 = FMath::Min(FMath::FloorToInt(FY), Grid.NumY - 2);
	const float TX = FX - X0;
	const float TY = FY - Y0;

	const float H00 = Heights[Y0 * Grid.NumX + X0];
	const float H10 = Heights[Y0 * Grid.NumX + X0 + 1];
	const float H01 = Heights[(Y0 + 1) * Grid.NumX + X0];
	const float H11 = Heights[(Y0 + 1) * Grid.NumX + X0 + 1];

	// Interpolate on the same triangle the mesh uses, so actors sit exactly on the surface. Each cell splits along the
	// diagonal whose corners differ less in height (HeliAce island-back-coast REQ-10: contours such as the waterline
	// follow the ground instead of zigzagging across a fixed diagonal); ties keep V1 -> V2. Shared with ATerrainGenerator's
	// BuildMesh via SplitsAlongV0V3.
	if (SplitsAlongV0V3(H00, H10, H01, H11))
	{
		// Diagonal V0 -> V3: triangles (V0, V2, V3) where TY >= TX and (V0, V3, V1) where TX > TY.
		return TY >= TX
			? H00 + TX * (H11 - H01) + TY * (H01 - H00)
			: H00 + TX * (H10 - H00) + TY * (H11 - H10);
	}
	return (TX + TY <= 1.f)
		? H00 + TX * (H10 - H00) + TY * (H01 - H00)
		: H11 + (1.f - TX) * (H01 - H11) + (1.f - TY) * (H10 - H11);
}
