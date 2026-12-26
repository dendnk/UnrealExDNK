#include "TerrainHeightField.h"

#include "Algo/AnyOf.h"
#include "Algo/BinarySearch.h"
#include "Async/ParallelFor.h"
#include "Math/RandomStream.h"
#include "TerrainCoastline.h"
#include "TerrainIslandEnds.h"

using namespace TerrainIslandEnds;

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

	/**
	 * Grid without its inserted columns (FTerrainGrid::InsertColumns): the regular layout, fine end included. The lane
	 * profile's shaping and the island run-in are built on it (HeliAce lane-water-features REQ-8): both depend on the column
	 * spacing (the range and slope fit count columns, the run-in's smooth-min feedback never lets go on 2.5 m columns), so
	 * on the regular layout a feature's columns can't move the run-ins or the lane away from the feature.
	 */
	FTerrainGrid RegularColumns(const FTerrainGrid& Grid, float SizeX)
	{
		FTerrainGrid Regular = Grid;
		if (Grid.Columns.IsEmpty() || Grid.StepX <= 0.f)
		{
			return Regular;
		}
		Regular.Columns.Reset();
		if (Grid.FineFrom != INDEX_NONE && Grid.FineStepX > 0.f)
		{
			// The fine end starts on a regular column; an inserted column may have replaced it, so take the one at or before.
			const int32 FineFrom = FMath::FloorToInt((Grid.Columns[FMath::Clamp(Grid.FineFrom, 0, Grid.NumX - 1)] + 0.01f) / Grid.StepX);
			const float FineStart = FineFrom * Grid.StepX;
			Regular.FineFrom = FineFrom;
			Regular.NumX = FineFrom + FMath::Max(1, FMath::RoundToInt((SizeX - FineStart) / Grid.FineStepX)) + 1;
		}
		else
		{
			Regular.FineFrom = INDEX_NONE;
			Regular.NumX = FMath::RoundToInt(SizeX / Grid.StepX) + 1;
		}
		return Regular;
	}

	/** Values per column of From, linearly interpolated at To's columns (same SizeX). */
	void ResampleColumns(const FTerrainGrid& From, TConstArrayView<float> Values, const FTerrainGrid& To, float SizeX, TArray<float>& Out)
	{
		Out.SetNumUninitialized(To.NumX);
		for (int32 X = 0; X < To.NumX; ++X)
		{
			const float FX = From.ColumnAt(To.ColumnX(X, SizeX), SizeX);
			const int32 X0 = FMath::Min(FMath::FloorToInt(FX), From.NumX - 2);
			Out[X] = FMath::Lerp(Values[X0], Values[X0 + 1], FMath::Clamp(FX - X0, 0.f, 1.f));
		}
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
	 * Cliffs (terrain-profile-features T15b): the smooth profile is first shaped exactly as without them, then per column
	 * held inside the range minus that column's step (raised under a drop, lowered under a rise, slope-limited outward)
	 * and made level across each face, then the steps are added. So the result stays in range, every face has its cliff's
	 * exact rise, and away from the features the profile (and with it the run-ins) is the one without features.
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

		// The smooth profile is shaped on the regular columns and interpolated onto the inserted ones (RegularColumns).
		const float MaxSlope = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(Corridor.MaxSlopeDeg, 0.f, 89.f)));
		auto ShapeSmooth = [&](const FTerrainGrid& G, TArray<float>& Out)
		{
			Out.SetNumUninitialized(G.NumX);
			for (int32 X = 0; X < G.NumX; ++X)
			{
				Out[X] = FTerrainHeightField::SampleBase(ProfileParams, NoiseOffset, G.ColumnX(X, Params.SizeX), Corridor.CenterY, bApplyMask);
			}
			const TBitArray<> NoFaces(false, G.NumX);
			// The fine end starts past the lane, so every step over StartX..EndX is StepX long.
			const float MaxStep = MaxSlope * G.StepX;
			const int32 Passes = Corridor.bRemapToRange ? FMath::Clamp(Corridor.RemapPasses, 1, 8) : 1;
			for (int32 Pass = 0; Pass < Passes; ++Pass)
			{
				if (Corridor.bRemapToRange)
				{
					RemapProfile(G, HalfX, StartX, EndX, Low, High, Out);
					if (Corridor.SlopeFitShare > 0.f)
					{
						FitProfileSlope(G, HalfX, StartX, EndX, Low, MaxStep, Corridor.SlopeFitShare, NoFaces, Out);
					}
				}
				for (float& H : Out)
				{
					H = FMath::Clamp(H, Low, High);
				}
				LimitProfileSlope(G, MaxSlope, NoFaces, Out);
			}
		};
		if (Grid.Columns.IsEmpty())
		{
			ShapeSmooth(Grid, OutProfile);
		}
		else
		{
			const FTerrainGrid Regular = RegularColumns(Grid, Params.SizeX);
			TArray<float> RegularProfile;
			ShapeSmooth(Regular, RegularProfile);
			ResampleColumns(Regular, RegularProfile, Grid, Params.SizeX, OutProfile);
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

		if (!Corridor.Cliffs.IsEmpty())
		{
			auto Length = [&](int32 X) { return Faces[X] ? 0.f : Grid.StepAfter(X); };
			for (int32 Pass = 0; Pass < 4; ++Pass)
			{
				// Raise under drops (floor Low - step), spread outward at MaxSlope ...
				for (int32 X = 0; X < Grid.NumX; ++X)
				{
					OutProfile[X] = FMath::Max(OutProfile[X], Low - Steps[X]);
				}
				for (int32 X = 1; X < Grid.NumX; ++X)
				{
					OutProfile[X] = FMath::Max(OutProfile[X], OutProfile[X - 1] - MaxSlope * Length(X - 1));
				}
				for (int32 X = Grid.NumX - 2; X >= 0; --X)
				{
					OutProfile[X] = FMath::Max(OutProfile[X], OutProfile[X + 1] - MaxSlope * Length(X));
				}
				// ... then lower under rises (ceiling High - step); level across the faces.
				for (int32 X = 0; X < Grid.NumX; ++X)
				{
					OutProfile[X] = FMath::Min(OutProfile[X], High - Steps[X]);
				}
				LimitProfileSlope(Grid, MaxSlope, Faces, OutProfile);
			}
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
		// The inner end of the regular row cell (StepY apart) the step lies in: rows inserted inside a cell (a pond's shore
		// lines, lane-water-features) all take that cell's slope, so they never ramp the bank up faster than regular rows.
		auto InnerPastAt = [&](int32 Prev, int32 Y)
		{
			const float FromStart = Grid.RowY(Prev, HalfY * 2.f) + HalfY;
			const bool bPlus = Y > Prev;
			const float Cell = Grid.StepY > 0.f
				? (bPlus ? FMath::FloorToFloat(FromStart / Grid.StepY + 0.001f) : FMath::CeilToFloat(FromStart / Grid.StepY - 0.001f)) * Grid.StepY
				: FromStart;
			return FMath::Abs(Cell - HalfY - Corridor.CenterY) - Corridor.HalfWidth;
		};
		auto Limit = [&](int32 Y, int32 Prev)
		{
			// The step's inner end sets its slope, so the first row past the edge gets exactly BankEdgeSlopeDeg.
			const float Step = MaxStepAt(Grid.Rows.IsEmpty() ? PastAt(Prev) : InnerPastAt(Prev, Y)) * FMath::Abs(Grid.RowY(Y, HalfY * 2.f) - Grid.RowY(Prev, HalfY * 2.f));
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

	/**
	 * The lane's run-in at both island tips (HeliAce specs/<status>-island-coastline-rebuild REQ-5, D1, D3): an envelope
	 * at beach height where the coastline crosses the lane's centre line, rising inland at SlopeDeg. Every row's profile
	 * goes through SmoothMin with it, so the lane starts and ends at beach height and eases into its noise profile.
	 */
	struct FIslandRunIn
	{
		/** Steepest run-in along the lane (D1), degrees. */
		static constexpr float SlopeDeg = 8.f;
		/** Smooth-min blend where the run-in meets the profile, cm (no kink). */
		static constexpr float Blend = 100.f;

		float BeachTopZ = 0.f;
		/** Where the coastline crosses the lane's centre line, local X. */
		float BackTipX = 0.f;
		float FrontTipX = 0.f;
		float Slope = 0.f;

		void Init(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, const FIslandCoastline& Coast)
		{
			BeachTopZ = Params.WaterLevel + Corridor.BeachHeight;
			const FVector2D Tips = Coast.CrossingsAtY(Corridor.CenterY);
			BackTipX = Tips.X;
			FrontTipX = Tips.Y;
			Slope = FMath::Tan(FMath::DegreesToRadians(SlopeDeg));
		}

		/**
		 * Clear start (REQ-6): over this distance from each tip the lane rises at most SlopeDeg, also where the plain run-in
		 * already let go and the lane's own profile climbs at its MaxSlopeDeg (15 deg seen at +130 m). Spawn sits 2 m past
		 * the back tip; the check runs 150 m from it.
		 */
		static constexpr float ClearLength = 16000.f;

		/** Per column: the envelope the lane rows go through (+inf where it never binds). */
		TArray<float> Lane;
		/** Up to here a binding column belongs to the back run-in, past it to the front one (BuildLane): the island's middle, or where a run-in that crossed it let go. */
		TOptional<float> SplitX;

		/** The plain run-in: beach height at both tips, rising inland at SlopeDeg. Far rows keep this one. */
		float Envelope(float PX) const
		{
			return BeachTopZ + Slope * FMath::Max(FMath::Min(PX - BackTipX, FrontTipX - PX), 0.f);
		}

		/**
		 * The lane's envelope from its profile before the run-in: from each tip it climbs at most Slope per cm, but never
		 * more than Blend above the profile, so where the profile stays under SlopeDeg the smooth min leaves it exact. Past
		 * ClearLength it stops at the first column that no longer binds (no seam). A run-in still below the profile at the
		 * island's middle goes on past it: cut off there, the ground jumped (HeliAce terrain-profile-features, 4.3 m on seed 7).
		 */
		void BuildLane(const FTerrainGrid& Grid, float SizeX, TConstArrayView<float> Profile)
		{
			// On the regular columns, interpolated onto the inserted ones: on 2.5 m columns the smooth-min feedback keeps
			// the cap under Free for good, so a feature's columns ran the run-in on to the middle (lane-water-features REQ-8).
			if (!Grid.Columns.IsEmpty())
			{
				const FTerrainGrid Regular = RegularColumns(Grid, SizeX);
				TArray<float> RegularProfile;
				ResampleColumns(Grid, Profile, Regular, SizeX, RegularProfile);
				BuildLane(Regular, SizeX, RegularProfile);
				TArray<float> RegularLane = MoveTemp(Lane);
				// Where the run-in lets go, the first free column takes the lowest value that leaves its profile alone: toward the
				// plain envelope high above, the ground would close the last bit within the first inserted column.
				auto Holds = [&RegularProfile](const TArray<float>& Values, int32 X) { return Values.IsValidIndex(X) && Values[X] < RegularProfile[X] + Blend; };
				const TArray<float> Held = RegularLane;
				for (int32 X = 0; X < Held.Num(); ++X)
				{
					if (!Holds(Held, X) && (Holds(Held, X - 1) || Holds(Held, X + 1)))
					{
						RegularLane[X] = RegularProfile[X] + Blend;
					}
				}
				ResampleColumns(Regular, RegularLane, Grid, SizeX, Lane);
				return;
			}
			Lane.Init(TNumericLimits<float>::Max(), Grid.NumX);
			const float MidX = (BackTipX + FrontTipX) * 0.5f;
			// Returns the last X the run-in from this tip holds.
			auto Pass = [&](int32 First, int32 Last, int32 Dir, float TipX)
			{
				float HeldX = TipX;
				float PrevX = TipX;
				float PrevZ = BeachTopZ;
				for (int32 X = First; X != Last + Dir; X += Dir)
				{
					const float PX = Grid.ColumnX(X, SizeX);
					const float Dist = (PX - TipX) * Dir;
					if (Dist < 0.f)
					{
						continue;
					}
					const float Cap = PrevZ + Slope * FMath::Abs(PX - PrevX);
					const float Free = Profile[X] + Blend;
					if ((Dist > ClearLength || (PX - MidX) * Dir > 0.f) && Cap >= Free)
					{
						break;
					}
					const float Z = FMath::Min(Cap, Free);
					Lane[X] = FMath::Min(Lane[X], Z);
					PrevX = PX;
					HeldX = PX;
					// The next cap climbs from the ground the rows get (the smooth min), not from the envelope: from the
					// envelope, Blend above the profile, the first capped column rose Blend plus SlopeDeg in one cell
					// (10.9 deg per 10 m cell, terrain-profile-features T15d).
					PrevZ = SmoothMin(Profile[X], Z, Blend);
				}
				return HeldX;
			};
			const float BackHeldX = Pass(0, Grid.NumX - 1, 1, BackTipX);
			const float FrontHeldX = Pass(Grid.NumX - 1, 0, -1, FrontTipX);
			SplitX = MidX;
			if (BackHeldX < FrontHeldX)
			{
				SplitX = BackHeldX > MidX ? BackHeldX : FMath::Min(MidX, FrontHeldX - 1.f);
			}
			// Outside the tips and between the stretches the plain run-in still binds the lane.
			for (int32 X = 0; X < Grid.NumX; ++X)
			{
				Lane[X] = FMath::Min(Lane[X], Envelope(Grid.ColumnX(X, SizeX)));
			}
		}

		/** Polynomial smooth min with blend K: min(A, B) once they differ by K or more, never above it. */
		static float SmoothMin(float A, float B, float K)
		{
			const float H = FMath::Clamp(0.5f + 0.5f * (B - A) / K, 0.f, 1.f);
			return FMath::Lerp(B, A, H) - K * H * (1.f - H);
		}

		/**
		 * The run-in ends on a lane profile taken before the envelope: the last X behind SplitX and the first X past it
		 * where the envelope binds (the profile within Blend of it, or above; the lane envelope once BuildLane ran). An end
		 * that never binds is its tip X.
		 */
		FVector2D Ends(const FTerrainGrid& Grid, float SizeX, TConstArrayView<float> Profile) const
		{
			// On the regular columns like BuildLane, so a feature's columns never move the ends.
			if (!Grid.Columns.IsEmpty())
			{
				const FTerrainGrid Regular = RegularColumns(Grid, SizeX);
				FIslandRunIn RegularRunIn = *this;
				TArray<float> RegularProfile;
				ResampleColumns(Grid, Profile, Regular, SizeX, RegularProfile);
				if (Lane.Num() == Grid.NumX)
				{
					ResampleColumns(Grid, Lane, Regular, SizeX, RegularRunIn.Lane);
				}
				else
				{
					RegularRunIn.Lane.Reset();
				}
				return RegularRunIn.Ends(Regular, SizeX, RegularProfile);
			}
			const float MidX = SplitX.Get((BackTipX + FrontTipX) * 0.5f);
			FVector2D Out(BackTipX, FrontTipX);
			for (int32 X = 0; X < Grid.NumX; ++X)
			{
				const float PX = Grid.ColumnX(X, SizeX);
				const float Env = Lane.IsValidIndex(X) ? Lane[X] : Envelope(PX);
				if (PX < BackTipX || PX > FrontTipX || Profile[X] <= Env - Blend + 1.f)
				{
					continue;
				}
				if (PX <= MidX)
				{
					Out.X = FMath::Max(Out.X, PX);
				}
				else
				{
					Out.Y = FMath::Min(Out.Y, PX);
				}
			}
			return Out;
		}
	};

	/**
	 * The island's shore as one function of the signed distance to its coastline and where along the coast it is
	 * (HeliAce specs/<status>-island-coastline-rebuild REQ-3, REQ-4): the land eases down to the beach top by the distance,
	 * then one even slope runs from the beach top through the waterline to ShelfEndDepth, then a short drop to the seabed.
	 * The widths blend along the coast with the coastline's back/front shares, so the sides and the ends meet without a seam.
	 */
	struct FIslandShore
	{
		/** Narrowest beach (beach top to the drop's foot) on any coast, cm. */
		static constexpr float MinBeachWidth = 1500.f;
		/**
		 * Beach at the back (start) and front (end) tips, cm (island-back-coast REQ-8: wide, so both ends sink slowly through
		 * the visible shallows; the back's is shorter so its dry land stays close behind the lane's start).
		 */
		static constexpr float BackTipBeachWidth = 5500.f;
		static constexpr float FrontTipBeachWidth = 7000.f;
		/** How far inland from the coastline the land eases down to the beach top at both tips, cm (the old cap's length). */
		static constexpr float TipInlandWidth = 4500.f;
		/** Share of the beach that is the even slope down to ShelfEndDepth; the rest is the drop to the seabed. */
		static constexpr float ShelfShare = 0.85f;
		/** The even slope ends this deep, under opaque water (findings-2026-11-10 T28), cm. */
		static constexpr float ShelfEndDepth = 250.f;
		/** Past the sides' land edge the descent keeps today's width (finding #84: the shore minus its beach). */
		static constexpr float MaxBeachShare = 0.75f;
		/** Lower bound slack of the cheap nearest-vertex test (two half node diagonals plus half a vertex spacing), cm. */
		static constexpr float CheapBoundSlack = 400.f;

		FIslandCoastline Coast;
		FCoastDistanceField Field;
		float MidY = 0.f;
		float PlusShareHalf = 1.f;
		float BeachTopZ = 0.f;
		float ShelfEndZ = 0.f;
		float SeabedZ = 0.f;
		float LowZ = 0.f;
		/** The lane's run-in at both tips (REQ-5). */
		FIslandRunIn RunIn;
		/** Per side (-Y, +Y): beach width and the descent outside the land edge. */
		float SideBeach[2] = { MinBeachWidth, MinBeachWidth };
		float SideDescent[2] = { 0.f, 0.f };

		bool IsValid() const { return Coast.IsValid() && Field.IsValid(); }

		void Init(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, float Low)
		{
			Coast = FIslandCoastline::Build(Params, Corridor);
			if (!Coast.IsValid())
			{
				return;
			}
			const FBox2D Bounds(FVector2D(-Params.SizeX * 0.5f, -Params.SizeY * 0.5f), FVector2D(Params.SizeX * 0.5f, Params.SizeY * 0.5f));
			Field.Build(Coast, Bounds);
			const float HalfLand = FMath::Max((Corridor.LandPlusY + Corridor.LandMinusY) * 0.5f, 1.f);
			MidY = Corridor.CenterY + (Corridor.LandPlusY - Corridor.LandMinusY) * 0.5f;
			// The side widths switch from -Y to +Y across the middle 60 % of the land's width: only the tips ever see the blend.
			PlusShareHalf = HalfLand * 0.6f;
			BeachTopZ = Params.WaterLevel + Corridor.BeachHeight;
			ShelfEndZ = Params.WaterLevel - FMath::Min(FMath::Max(ShelfEndDepth, Corridor.BeachHeight), Params.SeaDepth);
			SeabedZ = Params.WaterLevel - Params.SeaDepth;
			LowZ = Low;
			RunIn.Init(Params, Corridor, Coast);
			const float Beaches[2] = { Corridor.BeachWidthMinusY, Corridor.BeachWidthPlusY };
			const float Shores[2] = { Corridor.ShoreMinusY, Corridor.ShorePlusY };
			for (int32 Side = 0; Side < 2; ++Side)
			{
				SideBeach[Side] = FMath::Max(Beaches[Side], MinBeachWidth);
				SideDescent[Side] = FMath::Max(FMath::Max(Shores[Side], SideBeach[Side] / MaxBeachShare) - SideBeach[Side], 0.f);
			}
		}

		/** Widths at a coast point: where the descent ends seaward of the coastline (Out), its length (Inland), the beach. */
		void Widths(float BackShare, float FrontShare, float PY, float& OutOut, float& OutInland, float& OutBeach) const
		{
			const float Plus = FMath::SmoothStep(0.f, 1.f, 0.5f + 0.5f * (PY - MidY) / PlusShareHalf);
			const float Descent = FMath::Lerp(SideDescent[0], SideDescent[1], Plus);
			const float Side = FMath::Lerp(SideBeach[0], SideBeach[1], Plus);
			const float Tip = FMath::Clamp(FMath::Max(BackShare, FrontShare), 0.f, 1.f);
			// Sides: the descent runs outside the land edge as before (Out = Descent). Tips: it moves inside the coastline
			// over TipInlandWidth, so the coastline is where the beach starts (Out = 0) and the dry land ends right there.
			OutOut = (1.f - Tip) * Descent;
			OutInland = FMath::Max(FMath::Lerp(Descent, TipInlandWidth, Tip), 1.f);
			OutBeach = FMath::Max(Side + (BackTipBeachWidth - Side) * BackShare + (FrontTipBeachWidth - Side) * FrontShare, MinBeachWidth);
		}

		/** Height at signed distance D (> 0 on land) from the land height Land. */
		float Height(float D, float Out, float Inland, float Beach, float Land) const
		{
			const float T = (D + Out) / Inland;
			if (T >= 1.f)
			{
				return Land;
			}
			if (T > 0.f)
			{
				return FMath::Lerp(BeachTopZ, Land, FMath::SmoothStep(0.f, 1.f, T));
			}
			// D8 everywhere: one even slope from the beach top down past the depth where the water turns opaque.
			const float Sea = -(D + Out);
			const float Shelf = Beach * ShelfShare;
			if (Sea < Shelf)
			{
				return FMath::Lerp(BeachTopZ, ShelfEndZ, Sea / Shelf);
			}
			const float Drop = Beach - Shelf;
			return Sea < Beach ? FMath::Lerp(ShelfEndZ, SeabedZ, FMath::SmoothStep(0.f, 1.f, (Sea - Shelf) / Drop)) : SeabedZ;
		}

		/** Where a point sits against the coast: signed distance (> 0 on land) and the widths there. */
		struct FCoastPoint
		{
			float D = 0.f;
			float Out = 0.f;
			float Inland = 1.f;
			float Beach = MinBeachWidth;
			/** Tip share there: 0 on the sides, 1 at a tip. */
			float Tip = 0.f;
		};

		/**
		 * Exact distances only near the coast: a cheap lower bound from the raster's nearest vertex skips the search where
		 * the point is surely full land or seabed (then D is that bound, past every reach, with its sign).
		 */
		FCoastPoint Locate(float PX, float PY) const
		{
			FCoastPoint Point;
			const FVector2D P(PX, PY);
			const FVector2D Local = (P - Field.Origin) / Field.Cell;
			const int32 NX = FMath::Clamp(FMath::RoundToInt(Local.X), 0, Field.NumX - 1);
			const int32 NY = FMath::Clamp(FMath::RoundToInt(Local.Y), 0, Field.NumY - 1);
			const int32 Vertex = Field.Feature[NY * Field.NumX + NX];
			const FVector2D ToP = P - Coast.Points[Vertex];
			const float Bound = float(ToP.Size()) - CheapBoundSlack;
			if (Bound > 0.f)
			{
				// Widest reach at shares up to 0.2 above this vertex's (shares change by at most ~0.03 per vertex).
				const float Back = FMath::Min(Coast.BackShares[Vertex] + 0.2f, 1.f);
				const float Front = FMath::Min(Coast.FrontShares[Vertex] + 0.2f, 1.f);
				const bool bSea = FVector2D::DotProduct(ToP, Coast.Normals[Vertex]) > 0.f;
				const float Reach = bSea
					? FMath::Max(SideDescent[0], SideDescent[1]) + FMath::Max3(FMath::Max(SideBeach[0], SideBeach[1]), BackTipBeachWidth * Back, FrontTipBeachWidth * Front)
					: TipInlandWidth * FMath::Max(Back, Front);
				if (Bound > Reach)
				{
					Point.D = bSea ? -Bound : Bound;
					return Point;
				}
			}
			float Back = 0.f;
			float Front = 0.f;
			Point.D = Field.Sample(Coast, P, &Back, &Front);
			Widths(Back, Front, PY, Point.Out, Point.Inland, Point.Beach);
			Point.Tip = FMath::Clamp(FMath::Max(Back, Front), 0.f, 1.f);
			return Point;
		}

		/**
		 * The lane centre's coast point: at the tips the lane skips the inland ease, since the run-in (FIslandRunIn) already
		 * brings it down to the beach top at 8 degrees; an ease on top of it would steepen the run-in (REQ-5, REQ-6).
		 */
		FCoastPoint LaneCentre(float PX, float CenterY) const
		{
			FCoastPoint Point = Locate(PX, CenterY);
			Point.Inland = FMath::Max(FMath::Lerp(Point.Inland, 1.f, Point.Tip), 1.f);
			return Point;
		}

		/**
		 * Shaped height at (PX, PY) from the land height H. In the lane (LaneWeight 1) the shore uses the lane centre's
		 * point (Centre), so the lane stays level across where the land eases down to a round tip.
		 */
		float Shape(float PX, float PY, float H, const FCoastPoint& Centre, float LaneWeight) const
		{
			const float Land = FMath::Max(H, LowZ);
			FCoastPoint Point = LaneWeight < 1.f ? Locate(PX, PY) : Centre;
			if (LaneWeight > 0.f && LaneWeight < 1.f)
			{
				Point.D = FMath::Lerp(Point.D, Centre.D, LaneWeight);
				Point.Out = FMath::Lerp(Point.Out, Centre.Out, LaneWeight);
				Point.Inland = FMath::Lerp(Point.Inland, Centre.Inland, LaneWeight);
				Point.Beach = FMath::Lerp(Point.Beach, Centre.Beach, LaneWeight);
			}
			return Height(Point.D, Point.Out, Point.Inland, Point.Beach, Land);
		}
	};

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

	/** This cliff's roughness: the corridor's CliffRoughness times the cliff's RoughnessScale (terrain-profile-features). */
	float CliffRoughnessOf(const FTerrainCorridor& Corridor, const FTerrainCliff& Cliff)
	{
		return FMath::Clamp(Corridor.CliffRoughness, 0.f, 1.f) * FMath::Clamp(Cliff.RoughnessScale, 0.f, 1.f);
	}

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
		const bool bRough = CliffRoughnessOf(Corridor, Cliff) > 0.f;
		// The lip and toe shrink with the cliff's RoughnessScale (terraces and pits: steps too close for full ones).
		const float ZoneScale = FMath::Clamp(Cliff.RoughnessScale, 0.f, 1.f);
		const float LipDepth = Corridor.CliffLipDepth * ZoneScale;
		const float ToeDepth = Corridor.CliffToeDepth * ZoneScale;
		if (bRough && LipDepth > 0.f)
		{
			Layout.LipDepth = LipDepth;
			Layout.Us.Add(-LipDepth);
			Layout.Us.Add(-LipDepth * 0.5f);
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
		if (bRough && ToeDepth > 0.f)
		{
			Layout.ToeDepth = ToeDepth;
			for (const float Share : CliffToeColumnShares)
			{
				Layout.Us.Add(Layout.Run + ToeDepth * Share);
			}
			Layout.Us.Add(Layout.Run + ToeDepth);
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
		if (FMath::Clamp(Corridor.CliffRoughness, 0.f, 1.f) <= 0.f)
		{
			return;
		}
		const float FacetMin = FMath::Tan(FMath::DegreesToRadians(CliffFacetMinDeg));
		const float FacetMax = FMath::Tan(FMath::DegreesToRadians(CliffFacetMaxDeg));
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			const float Roughness = CliffRoughnessOf(Corridor, Cliff);
			const FCliffZoneLayout Layout = MakeCliffZoneLayout(Corridor, Cliff);
			if (Roughness <= 0.f || Layout.Drop <= 1.f)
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

	/** Steepest side of a spire, degrees: as steep as a cliff facet gets (CliffFacetMaxDeg). */
	constexpr float SpireMaxSideDeg = 85.f;

	/**
	 * terrain-profile-features: every spire raised from the ground as built. Level plateau out to TopRadius, Height above the
	 * ground at the centre whatever the slope there, then a smoothstep down to the ground at BaseRadius (along Y both radii are
	 * scaled by YSquash). The height is capped so the
	 * steepest side stays at SpireMaxSideDeg; the footprint (MinX..MaxX) never changes.
	 */
	void ApplySpires(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, const FTerrainCorridor& Corridor, TArray<float>& Heights)
	{
		for (const FTerrainSpire& Spire : Corridor.Spires)
		{
			const float Base = FMath::Max(Spire.BaseRadius, 100.f);
			const float Top = FMath::Clamp(Spire.TopRadius, 0.f, Base - 50.f);
			// Smoothstep's steepest point is 1.5x its mean slope over Base - Top.
			const float Height = FMath::Min(Spire.Height, (Base - Top) * FMath::Tan(FMath::DegreesToRadians(SpireMaxSideDeg)) / 1.5f);
			if (Height <= 0.f)
			{
				continue;
			}
			const float Squash = FMath::Max(Spire.YSquash, 0.25f);
			const float PlateauZ = Height + FTerrainHeightField::SampleGrid(Heights, Grid, Params.SizeX, Params.SizeY, Spire.X, Corridor.CenterY);
			const int32 X0 = FMath::FloorToInt(Grid.ColumnAt(Spire.X - Base, Params.SizeX));
			const int32 X1 = FMath::CeilToInt(Grid.ColumnAt(Spire.X + Base, Params.SizeX));
			const int32 Y0 = FMath::FloorToInt(Grid.RowAt(Corridor.CenterY - Base * Squash, Params.SizeY));
			const int32 Y1 = FMath::CeilToInt(Grid.RowAt(Corridor.CenterY + Base * Squash, Params.SizeY));
			for (int32 Y = Y0; Y <= Y1; ++Y)
			{
				const float DY = (Grid.RowY(Y, Params.SizeY) - Corridor.CenterY) / Squash;
				for (int32 X = X0; X <= X1; ++X)
				{
					const float D = FMath::Sqrt(FMath::Square(Grid.ColumnX(X, Params.SizeX) - Spire.X) + FMath::Square(DY));
					if (D < Base)
					{
						const float T = FMath::Clamp((D - Top) / (Base - Top), 0.f, 1.f);
						float& H = Heights[Y * Grid.NumX + X];
						H = FMath::Lerp(PlateauZ, H, FMath::SmoothStep(0.f, 1.f, T));
					}
				}
			}
		}
	}

	/**
	 * terrain-profile-features: every water gap carved across the whole width, after the coast: open water at
	 * WaterLevel - Depth, each bank a smoothstep from that floor back to the ground as built. Ground already lower stays.
	 */
	/** Signed distance from P to a rounded box (centre C, half extents H, corner radius R): negative inside. */
	float RoundedBoxDistance(const FVector2D& P, const FVector2D& C, const FVector2D& H, float R)
	{
		R = FMath::Clamp(R, 0.f, FMath::Min(H.X, H.Y));
		const FVector2D Q(FMath::Abs(P.X - C.X) - (H.X - R), FMath::Abs(P.Y - C.Y) - (H.Y - R));
		const FVector2D Out(FMath::Max(Q.X, 0.f), FMath::Max(Q.Y, 0.f));
		return Out.Size() + FMath::Min(FMath::Max(Q.X, Q.Y), 0.f) - R;
	}

	/** lane-water-features: corner radius share of a pond's / islet's smaller half extent, so it reads as an oval. */
	constexpr float WaterShapeRoundness = 0.9f;
	/** lane-water-features: depth at the outer edge of the shallow shelf, cm. */
	constexpr float WaterShelfDepth = 100.f;

	/**
	 * lane-water-features: the shore profile of a pond or an islet at signed distance S from the waterline at height Water
	 * (+ toward land, - into the water): the ground H past BankRun, eased to the beach top, a dry beach down to the
	 * waterline, a shallow shelf, then a <= 45 deg drop to the floor.
	 */
	float ShoreProfileZ(const FTerrainWaterGap& Gap, float S, float H, float Water, float BeachHeight, float Floor)
	{
		const float Bank = FMath::Max(Gap.BankRun, 100.f);
		const float Beach = FMath::Clamp(Gap.BeachRun, 0.f, Bank - 50.f);
		const float BeachTop = Water + BeachHeight;
		float Z;
		if (S >= Bank)
		{
			return H;
		}
		if (S >= Beach)
		{
			Z = FMath::Lerp(BeachTop, H, FMath::SmoothStep(0.f, 1.f, (S - Beach) / (Bank - Beach)));
		}
		else if (S >= 0.f)
		{
			Z = Beach > 0.f ? FMath::Lerp(Water, BeachTop, S / Beach) : BeachTop;
		}
		else
		{
			const float Shelf = FMath::Max(Gap.ShelfRun, 1.f);
			const float Sea = -S;
			if (Sea <= Shelf)
			{
				Z = FMath::Lerp(Water, Water - WaterShelfDepth, Sea / Shelf);
			}
			else
			{
				// Smoothstep's steepest slope is 1.5 x the mean, so a run of 1.5 x the drop keeps it <= 45 deg.
				const float Drop = FMath::Max((Water - WaterShelfDepth) - Floor, 0.f);
				const float Run = FMath::Max(Drop * 1.5f, 1.f);
				Z = FMath::Lerp(Water - WaterShelfDepth, Floor, FMath::SmoothStep(0.f, 1.f, (Sea - Shelf) / Run));
			}
		}
		return Z;
	}

	/** The islets' shore at the sea's level: only ever cuts into the ground H. */
	float WaterShoreZ(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, const FTerrainWaterGap& Gap, float S, float H)
	{
		return FMath::Min(H, ShoreProfileZ(Gap, S, H, Params.WaterLevel, FMath::Max(Corridor.BeachHeight, 0.f),
			Params.WaterLevel - FMath::Max(Gap.Depth, WaterShelfDepth)));
	}

	/** lane-water-features-findings: outline noise of an islet's blob / of a cap, as a share of its X semi-axis. */
	constexpr float IsletNoise = 0.25f;
	constexpr float CapNoise = 0.06f;
	/** Smooth join of an islet's lane box with its blob, cm. */
	constexpr float IsletJoin = 500.f;
	/** Distance past the lane strip over which an islet's X limit widens from the lane box to box + Overhang, cm. */
	constexpr float IsletOverhangEase = 2000.f;
	/** Ease of the ground into an islet's top height, cm. */
	constexpr float IsletTopBlend = 200.f;

	/** Two sines over T in [-1, 1], in [-1, 1]. */
	struct FOutlineNoise
	{
		float Phase1 = 0.f;
		float Phase2 = 0.f;

		FOutlineNoise() = default;
		explicit FOutlineNoise(FRandomStream& Stream)
			: Phase1(Stream.FRand() * UE_TWO_PI)
			, Phase2(Stream.FRand() * UE_TWO_PI)
		{
		}

		float At(float T) const { return 0.6f * FMath::Sin(UE_PI * T + Phase1) + 0.4f * FMath::Sin(2.3f * UE_PI * T + Phase2); }
	};

	/** First-order signed distance to an ellipse with semi-axes A, B around the origin: negative inside, exact on the axes. */
	float EllipseDistance(float X, float Y, float A, float B)
	{
		const float K0 = FMath::Sqrt(FMath::Square(X / A) + FMath::Square(Y / B));
		const float K1 = FMath::Sqrt(FMath::Square(X / (A * A)) + FMath::Square(Y / (B * B)));
		return K1 > UE_SMALL_NUMBER ? K0 * (K0 - 1.f) / K1 : -FMath::Min(A, B);
	}

	/** Past the lane strip, the width still kept as the lane has it, then the ease out of it, cm (FWaterShore::EndDistance). */
	constexpr float CapLaneKeep = 500.f;
	constexpr float CapLaneEase = 1500.f;

	/** One side (-Y or +Y) of a rounded land end: the ellipse's X and Y semi-axes, from the lane centre. */
	FVector2D WaterCapAxes(const FTerrainCorridor& Corridor, const FTerrainWaterGap& Gap, bool bPlus)
	{
		const float Land = bPlus ? Corridor.LandPlusY : Corridor.LandMinusY;
		// Out to the natural waterline (FIslandShore: the descent, then the beach's slope down to the water), so the cap runs
		// into the side coast without a notch.
		const float Beach = FMath::Max(bPlus ? Corridor.BeachWidthPlusY : Corridor.BeachWidthMinusY, FIslandShore::MinBeachWidth);
		const float Shore = FMath::Max(bPlus ? Corridor.ShorePlusY : Corridor.ShoreMinusY, Beach / FIslandShore::MaxBeachShare);
		const float Reach = Land + Shore - 0.75f * Beach;
		// The narrow side gets a cap as long as the land's mean half width gives, or its corner stays nearly square.
		const float HalfLand = 0.5f * (Corridor.LandPlusY + Corridor.LandMinusY);
		return FVector2D(FMath::Max(Gap.CapShare * FMath::Max(Land, HalfLand), 0.f), FMath::Max(Reach, 100.f));
	}

	// off-lane-ponds: how a pond meets uneven ground. Its water only covers ground up to PondCut above and PondFill below the
	// beach top (the ground it was levelled to); past that the waterline follows the terrain, PondHeightToDistance cm of
	// shore distance per cm of height.
	constexpr float PondCut = 200.f;
	constexpr float PondFill = 100.f;
	constexpr float PondHeightToDistance = 3.f;
	/** The bed stays this far above the sea, so the sea plane never shows in a pond and it counts as dry land, cm. */
	constexpr float PondBedClearance = 110.f;
	/** Dry ground right beside a pond's surface is at least this far above it, cm. */
	constexpr float PondRim = 5.f;
	/** The shelf takes at most this share of the way from the waterline to a pond's deepest point, so a small one gets deep too. */
	constexpr float PondShelfShare = 0.3f;
	/** Share of the ground in a scenery pond's outline that may lie lower than the ground it is levelled to. */
	constexpr float PondLowShare = 0.25f;

	/** lane-water-features: the waterline of a Pond or Islets gap as a distance field, built once per gap. */
	struct FWaterShore
	{
		struct FIslet
		{
			FBox2D Box;
			FTerrainIsletShape Shape;
			FOutlineNoise Left;
			FOutlineNoise Right;
		};

		const FTerrainCorridor& Corridor;
		const FTerrainWaterGap& Gap;
		FVector2D CapAxes[2];
		FOutlineNoise CapNoises[4];
		TArray<FIslet, TInlineAllocator<8>> Islets;

		FWaterShore(const FTerrainCorridor& InCorridor, const FTerrainWaterGap& InGap)
			: Corridor(InCorridor)
			, Gap(InGap)
		{
			FRandomStream CapStream(Gap.CapSeed);
			for (FOutlineNoise& Noise : CapNoises)
			{
				Noise = FOutlineNoise(CapStream);
			}
			CapAxes[0] = WaterCapAxes(Corridor, Gap, false);
			CapAxes[1] = WaterCapAxes(Corridor, Gap, true);
			for (int32 Index = 0; Index < Gap.Islets.Num(); ++Index)
			{
				FIslet& Islet = Islets.AddDefaulted_GetRef();
				Islet.Box = Gap.Islets[Index];
				if (Gap.IsletShapes.IsValidIndex(Index))
				{
					Islet.Shape = Gap.IsletShapes[Index];
				}
				FRandomStream Stream(Islet.Shape.Seed);
				Islet.Left = FOutlineNoise(Stream);
				Islet.Right = FOutlineNoise(Stream);
			}
		}

		/** Land of one end of the sea: Out = how far past the end's lane tip toward the sea (negative on the land side). */
		float EndDistance(float Out, float Y, bool bFarEnd) const
		{
			const int32 Side = Y >= 0.f ? 1 : 0;
			const float A = CapAxes[Side].X;
			if (A <= 1.f)
			{
				return -Out;
			}
			const float B = CapAxes[Side].Y;
			const float Past = FMath::Abs(Y);
			const float T = FMath::Min(Past / B, 1.f);
			const FOutlineNoise& Noise = CapNoises[(bFarEnd ? 2 : 0) + Side];
			const float Axis = A * (1.f + CapNoise * (Noise.At(T) - Noise.At(0.f)));
			// Behind the ellipse's centre the land is whole.
			auto LandAt = [A, Axis, B, Past](float AtOut)
			{
				const float FromCentre = AtOut + A;
				return FMath::Max(-EllipseDistance(FMath::Max(FromCentre, 0.f), Past, Axis, B), -FromCentre);
			};
			const float S = LandAt(Out);
			// On the lane strip the ground stays as built past the bank (MinX / MaxX), whatever the outline recedes there: the
			// bank is squeezed into what is left of BankRun, so the lane keeps its level.
			const float Lane = 1.f - FMath::SmoothStep(0.f, 1.f, (Past - Corridor.HalfWidth - CapLaneKeep) / CapLaneEase);
			if (Lane <= 0.f || Out >= 0.f)
			{
				return S;
			}
			const float Bank = FMath::Max(Gap.BankRun, 100.f);
			const float Missing = FMath::Max(Bank - LandAt(-Bank), 0.f);
			return S + Lane * Missing * FMath::Square(FMath::Min(-Out / Bank, 1.f));
		}

		float IsletDistance(const FIslet& Islet, const FVector2D& P) const
		{
			const FVector2D Half = Islet.Box.GetExtent();
			const FVector2D Centre = Islet.Box.GetCenter();
			const float BoxS = -RoundedBoxDistance(P, Centre, Half, WaterShapeRoundness * FMath::Min(Half.X, Half.Y));
			const FTerrainIsletShape& Shape = Islet.Shape;
			if (!Shape.Blob.bIsValid)
			{
				return BoxS;
			}
			const FVector2D BlobCentre = Shape.Blob.GetCenter();
			const FVector2D Semi = FVector2D::Max(Shape.Blob.GetExtent(), FVector2D(100.f, 100.f));
			const float T = FMath::Clamp((P.Y - BlobCentre.Y) / Semi.Y, -1.f, 1.f);
			// A blob beside the lane (a scenery pond) has no point on it: skewed around its own centre, free of the lane's limit.
			const bool bOnLane = FMath::Abs(BlobCentre.Y) <= Semi.Y;
			const float LaneT = bOnLane ? -BlobCentre.Y / Semi.Y : 0.f;
			const float DX = P.X - (BlobCentre.X + Shape.Skew * (T - LaneT));
			const float Axis = Semi.X * (1.f + IsletNoise * (DX >= 0.f ? Islet.Right : Islet.Left).At(T));
			const float BlobS = -EllipseDistance(DX, P.Y - BlobCentre.Y, Axis, Semi.Y);
			const float Joined = -FIslandRunIn::SmoothMin(-BoxS, -BlobS, IsletJoin);
			// Never longer than the lane box on the lane, never further than Overhang past it beside the lane.
			const float Ease = bOnLane ? FMath::SmoothStep(0.f, 1.f, (float(FMath::Abs(P.Y)) - Corridor.HalfWidth) / IsletOverhangEase) : 1.f;
			const float Limit = Half.X + Shape.Overhang * Ease - FMath::Abs(P.X - Centre.X);
			return FMath::Min(Joined, Limit);
		}

		/** Signed distance from the waterline at (PX, PY), + toward land; OutIslet = the islet it belongs to, or INDEX_NONE. */
		float Distance(float PX, float PY, int32& OutIslet) const
		{
			OutIslet = INDEX_NONE;
			const FVector2D P(PX, PY - Corridor.CenterY);
			if (Gap.Shape == ETerrainWaterShape::Pond)
			{
				if (!Islets.IsEmpty())
				{
					// An islet turned inside out: water inside its outline.
					return -IsletDistance(Islets[0], P);
				}
				const FVector2D Half(FMath::Max(Gap.Width, 100.f) * 0.5f, FMath::Max(Gap.HalfWidthY, 100.f));
				return RoundedBoxDistance(P, FVector2D(Gap.StartX + Half.X, 0.f), Half, WaterShapeRoundness * FMath::Min(Half.X, Half.Y));
			}
			// Islets: land is the main island before StartX, the land after EndX and every islet.
			float S = FMath::Max(EndDistance(PX - Gap.StartX, P.Y, false), EndDistance(Gap.EndX() - PX, P.Y, true));
			for (int32 Index = 0; Index < Islets.Num(); ++Index)
			{
				const float IsletS = IsletDistance(Islets[Index], P);
				if (IsletS > S)
				{
					S = IsletS;
					OutIslet = Index;
				}
			}
			return S;
		}

		/** The ground H as an islet has it: above its top height eased down to it, keeping Relief of what's above. */
		float IsletGround(int32 Index, float WaterLevel, float H) const
		{
			const FTerrainIsletShape& Shape = Islets[Index].Shape;
			if (Shape.TopHeight <= 0.f)
			{
				return H;
			}
			const float Capped = FIslandRunIn::SmoothMin(H, WaterLevel + Shape.TopHeight, IsletTopBlend);
			return FMath::Lerp(Capped, H, FMath::Clamp(Shape.Relief, 0.f, 1.f));
		}
	};

	void ApplyWaterGaps(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, const FTerrainCorridor& Corridor, TArray<float>& Heights)
	{
		const float HalfY = Params.SizeY * 0.5f;
		for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
		{
			if (Gap.Shape == ETerrainWaterShape::Pond)
			{
				continue; // ApplyPonds
			}
			if (Gap.Shape != ETerrainWaterShape::Channel)
			{
				const FWaterShore Shore(Corridor, Gap);
				const FVector2D Carve = FTerrainHeightField::WaterCarveX(Corridor, Gap);
				const int32 X0 = FMath::Max(FMath::FloorToInt(Grid.ColumnAt(Carve.X, Params.SizeX)), 0);
				const int32 X1 = FMath::Min(FMath::CeilToInt(Grid.ColumnAt(Carve.Y, Params.SizeX)), Grid.NumX - 1);
				for (int32 X = X0; X <= X1; ++X)
				{
					const float PX = Grid.ColumnX(X, Params.SizeX);
					for (int32 Y = 0; Y < Grid.NumY; ++Y)
					{
						float& H = Heights[Y * Grid.NumX + X];
						int32 Islet = INDEX_NONE;
						const float S = Shore.Distance(PX, Grid.RowY(Y, HalfY * 2.f), Islet);
						const float Ground = Islet != INDEX_NONE ? Shore.IsletGround(Islet, Params.WaterLevel, H) : H;
						H = WaterShoreZ(Params, Corridor, Gap, S, Ground);
					}
				}
				continue;
			}
			const float Floor = Params.WaterLevel - FMath::Max(Gap.Depth, 0.f);
			const float Bank = FMath::Max(Gap.BankRun, 100.f);
			const int32 X0 = FMath::FloorToInt(Grid.ColumnAt(Gap.MinX(), Params.SizeX));
			const int32 X1 = FMath::CeilToInt(Grid.ColumnAt(Gap.MaxX(), Params.SizeX));
			for (int32 X = X0; X <= X1; ++X)
			{
				const float PX = Grid.ColumnX(X, Params.SizeX);
				const float Out = FMath::Max(Gap.StartX - PX, PX - Gap.EndX());
				const float W = Out <= 0.f ? 0.f : FMath::SmoothStep(0.f, 1.f, Out / Bank);
				if (W >= 1.f)
				{
					continue;
				}
				for (int32 Y = 0; Y < Grid.NumY; ++Y)
				{
					float& H = Heights[Y * Grid.NumX + X];
					H = FMath::Min(H, FMath::Lerp(Floor, H, W));
				}
			}
		}
	}

	/**
	 * Distance of every vertex with Stop < 0 to the line where Stop crosses 0, cm (at least 1): the crossing is interpolated
	 * on the edges beside it, then carried on over the 8 neighbours. TNumericLimits::Max when nothing stops the water.
	 */
	TArray<float> DistanceToStop(const TArray<float>& Stop, const FTerrainGrid& Grid, const FTerrainHeightParams& Params, const FIntPoint& Min, int32 NumX, int32 NumY)
	{
		TArray<float> Distance;
		Distance.Init(TNumericLimits<float>::Max(), Stop.Num());
		TArray<float> Xs, Ys;
		for (int32 X = 0; X < NumX; ++X)
		{
			Xs.Add(Grid.ColumnX(Min.X + X, Params.SizeX));
		}
		for (int32 Y = 0; Y < NumY; ++Y)
		{
			Ys.Add(Grid.RowY(Min.Y + Y, Params.SizeY));
		}
		auto Relax = [&](int32 X, int32 Y, int32 DX, int32 DY)
		{
			const int32 NX = X + DX, NY = Y + DY;
			const int32 I = Y * NumX + X;
			if (NX < 0 || NX >= NumX || NY < 0 || NY >= NumY || Stop[I] >= 0.f)
			{
				return;
			}
			const int32 N = NY * NumX + NX;
			const float Step = FMath::Sqrt(FMath::Square(Xs[NX] - Xs[X]) + FMath::Square(Ys[NY] - Ys[Y]));
			if (Stop[N] >= 0.f)
			{
				Distance[I] = FMath::Min(Distance[I], FMath::Max(Step * Stop[I] / (Stop[I] - Stop[N]), 1.f));
			}
			else if (Distance[N] < TNumericLimits<float>::Max())
			{
				Distance[I] = FMath::Min(Distance[I], Distance[N] + Step);
			}
		};
		constexpr int32 Around[4][2] = { { -1, 0 }, { -1, -1 }, { 0, -1 }, { 1, -1 } };
		// All 8 neighbours in both passes: every crossing is known before it is carried on.
		for (int32 Pass = 0; Pass < 2; ++Pass)
		{
			for (int32 K = 0; K < Stop.Num(); ++K)
			{
				const int32 I = Pass == 0 ? K : Stop.Num() - 1 - K;
				for (const int32 (&Offset)[2] : Around)
				{
					Relax(I % NumX, I / NumX, Offset[0], Offset[1]);
					Relax(I % NumX, I / NumX, -Offset[0], -Offset[1]);
				}
			}
		}
		return Distance;
	}

	/**
	 * off-lane-ponds: one pond, after everything else on the ground. Its level comes from the ground it lies in (the lane is
	 * flat there: PondLaneOffset; beside the lane a low percentile of the ground in the outline), the waterline follows the
	 * terrain (PondCut / PondFill), and only the water connected to its centre stays. The shore profile fills as well as
	 * cuts, so the downhill side gets a low bank. A pond whose centre is dry is left out, ground untouched.
	 */
	void ApplyPond(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, const FTerrainCorridor& Corridor, const FTerrainWaterGap& Gap,
		bool bScenery, TArray<float>& Heights, FTerrainPondField& Field)
	{
		if (Field.Ponds.Num() >= MAX_int8)
		{
			return;
		}
		const FWaterShore Shore(Corridor, Gap);
		const float Bank = FMath::Max(Gap.BankRun, 100.f);
		const float Beach = FMath::Clamp(Gap.BeachRun, 0.f, Bank - 50.f);
		const float BeachHeight = FMath::Max(Corridor.BeachHeight, 0.f);
		const FVector2D ReachY = FTerrainHeightField::PondReachY(Gap);

		FTerrainPondField::FPond Pond;
		Pond.bScenery = bScenery;
		Pond.Min.X = FMath::FloorToInt(Grid.ColumnAt(Gap.MinX(), Params.SizeX));
		Pond.Max.X = FMath::CeilToInt(Grid.ColumnAt(Gap.MaxX(), Params.SizeX));
		Pond.Min.Y = FMath::FloorToInt(Grid.RowAt(Corridor.CenterY + ReachY.X - Bank, Params.SizeY));
		Pond.Max.Y = FMath::CeilToInt(Grid.RowAt(Corridor.CenterY + ReachY.Y + Bank, Params.SizeY));
		const int32 NumX = Pond.Max.X - Pond.Min.X + 1;
		const int32 NumY = Pond.Max.Y - Pond.Min.Y + 1;
		auto VertexOf = [&](int32 I) { return (Pond.Min.Y + I / NumX) * Grid.NumX + Pond.Min.X + I % NumX; };

		// The outline, and the ground inside it.
		TArray<float> S;
		S.SetNumUninitialized(NumX * NumY);
		TArray<float> Inside;
		for (int32 I = 0; I < S.Num(); ++I)
		{
			int32 Unused = INDEX_NONE;
			S[I] = Shore.Distance(Grid.ColumnX(Pond.Min.X + I % NumX, Params.SizeX), Grid.RowY(Pond.Min.Y + I / NumX, Params.SizeY), Unused);
			if (S[I] < 0.f)
			{
				Inside.Add(Heights[VertexOf(I)]);
			}
		}
		if (Inside.IsEmpty())
		{
			return;
		}
		Pond.Centre = FVector2D(Gap.StartX + Gap.Width * 0.5f, Corridor.CenterY);
		float GroundZ;
		if (bScenery)
		{
			Pond.Centre.Y += (ReachY.X + ReachY.Y) * 0.5f;
			Inside.Sort();
			GroundZ = Inside[FMath::FloorToInt((Inside.Num() - 1) * PondLowShare)];
		}
		else
		{
			GroundZ = FTerrainHeightField::SampleGrid(Heights, Grid, Params.SizeX, Params.SizeY, Pond.Centre.X, Pond.Centre.Y);
		}
		const float BeachTop = FMath::Max(GroundZ, Params.WaterLevel + FTerrainHeightField::PondMinGround);
		Pond.Level = BeachTop - BeachHeight;

		// Where the terrain stops the water: >= 0 on ground too high or too low to carry it. Heights only say on which side of
		// that line a vertex lies; how deep the water is there follows from its distance to the line, as on the outline.
		TArray<float> Stop;
		Stop.SetNumUninitialized(S.Num());
		for (int32 I = 0; I < S.Num(); ++I)
		{
			const float Above = Heights[VertexOf(I)] - BeachTop;
			Stop[I] = FMath::Max(Above - PondCut, -Above - PondFill) * PondHeightToDistance;
		}
		const TArray<float> ToStop = DistanceToStop(Stop, Grid, Params, Pond.Min, NumX, NumY);
		for (int32 I = 0; I < S.Num(); ++I)
		{
			S[I] = FMath::Max(S[I], Stop[I] >= 0.f ? Stop[I] : -ToStop[I]);
		}

		// Water connected to the centre; cut-off pockets turn into dry beach.
		TBitArray<> Reached(false, S.Num());
		const int32 CentreX = FMath::Clamp(FMath::RoundToInt(Grid.ColumnAt(Pond.Centre.X, Params.SizeX)) - Pond.Min.X, 0, NumX - 1);
		const int32 CentreY = FMath::Clamp(FMath::RoundToInt(Grid.RowAt(Pond.Centre.Y, Params.SizeY)) - Pond.Min.Y, 0, NumY - 1);
		TArray<int32> Stack = { CentreY * NumX + CentreX };
		if (S[Stack[0]] >= 0.f)
		{
			return;
		}
		Reached[Stack[0]] = true;
		while (!Stack.IsEmpty())
		{
			const int32 I = Stack.Pop(EAllowShrinking::No);
			auto Visit = [&](bool bInside, int32 Next)
			{
				if (bInside && !Reached[Next] && S[Next] < 0.f)
				{
					Reached[Next] = true;
					Stack.Add(Next);
				}
			};
			Visit(I % NumX > 0, I - 1);
			Visit(I % NumX < NumX - 1, I + 1);
			Visit(I / NumX > 0, I - NumX);
			Visit(I / NumX < NumY - 1, I + NumX);
		}

		int32 Deepest = Reached.Find(true);
		for (TConstSetBitIterator<> It(Reached); It; ++It)
		{
			Deepest = S[It.GetIndex()] < S[Deepest] ? It.GetIndex() : Deepest;
		}
		// Between equally deep points the planned centre stays.
		const int32 Planned = CentreY * NumX + CentreX;
		if (S[Deepest] < S[Planned] - 1.f)
		{
			Pond.Centre = FVector2D(Grid.ColumnX(Pond.Min.X + Deepest % NumX, Params.SizeX), Grid.RowY(Pond.Min.Y + Deepest / NumX, Params.SizeY));
		}
		FTerrainWaterGap Profile = Gap;
		Profile.ShelfRun = FMath::Clamp(Gap.ShelfRun, 1.f, FMath::Max(-S[Deepest] * PondShelfShare, 1.f));

		const int8 Index = int8(Field.Ponds.Num());
		if (Field.PondIndex.Num() != Heights.Num())
		{
			Field.PondIndex.Init(-1, Heights.Num());
			Field.ShoreDistance.Init(FTerrainPondField::FarFromPonds, Heights.Num());
		}
		const float Floor = FMath::Max(Pond.Level - FMath::Max(Gap.Depth, WaterShelfDepth), Params.WaterLevel + PondBedClearance);
		for (int32 I = 0; I < S.Num(); ++I)
		{
			if (S[I] < 0.f && !Reached[I])
			{
				S[I] = Beach - S[I];
			}
			const int32 V = VertexOf(I);
			// A vertex another pond already holds stays with it (the planner keeps ponds apart).
			if (S[I] < Bank && Field.PondIndex[V] < 0)
			{
				Heights[V] = ShoreProfileZ(Profile, S[I], Heights[V], Pond.Level, BeachHeight, Floor);
				Field.PondIndex[V] = Index;
				Field.ShoreDistance[V] = S[I];
			}
		}
		// The surface covers every cell with a wet corner (PondOfCell): no dry corner of one lies below it, also where steep
		// ground takes the shore from wet to bank within one cell.
		for (int32 Y = Pond.Min.Y; Y < Pond.Max.Y; ++Y)
		{
			for (int32 X = Pond.Min.X; X < Pond.Max.X; ++X)
			{
				const int32 V0 = Y * Grid.NumX + X;
				const int32 Corners[] = { V0, V0 + 1, V0 + Grid.NumX, V0 + Grid.NumX + 1 };
				if (Algo::AnyOf(Corners, [&](int32 V) { return Field.IsWet(V, Index); }))
				{
					for (const int32 V : Corners)
					{
						if (!Field.IsWet(V, Index))
						{
							Heights[V] = FMath::Max(Heights[V], Pond.Level + PondRim);
						}
					}
				}
			}
		}
		Pond.BeachRun = Beach;
		Pond.ShelfRun = Profile.ShelfRun;
		Pond.BankRun = Bank;
		Pond.BeachHeight = BeachHeight;
		Field.Ponds.Add(Pond);
	}

	/**
	 * off-lane-ponds REQ-8: height offset per column that levels the lane's smooth profile over every lane pond (shore rings
	 * included) and returns to it at MaxSlopeDeg. It goes on top of the run-in like the cliffs' steps and is exactly 0
	 * outside [EndsX.X, EndsX.Y] (the run-in ends), so the run-ins never move. Level across cliff zones and across the ponds
	 * levelled before, so a face keeps its rise and a pond its flat ground. Empty without lane ponds.
	 */
	TArray<float> PondLaneOffset(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, const FTerrainCorridor& Corridor,
		TConstArrayView<float> Smooth, TConstArrayView<float> Profile, const FVector2D& EndsX)
	{
		TArray<float> Offset;
		TArray<FVector2D> Level;
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			Level.Add(FTerrainHeightField::CliffZone(Corridor, Cliff));
		}
		const float MaxSlope = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(Corridor.MaxSlopeDeg, 0.f, 89.f)));
		for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
		{
			if (Gap.Shape != ETerrainWaterShape::Pond)
			{
				continue;
			}
			if (Offset.IsEmpty())
			{
				Offset.Init(0.f, Grid.NumX);
			}
			const int32 First = FMath::FloorToInt(Grid.ColumnAt(Gap.MinX(), Params.SizeX));
			const int32 Last = FMath::CeilToInt(Grid.ColumnAt(Gap.MaxX(), Params.SizeX));
			// Walking distance from the pond's range, level stretches not counted.
			TArray<float> Reach;
			Reach.Init(0.f, Grid.NumX);
			auto Length = [&](int32 X)
			{
				const float A = Grid.ColumnX(X, Params.SizeX);
				const float B = Grid.ColumnX(X + 1, Params.SizeX);
				return Level.ContainsByPredicate([A, B](const FVector2D& Zone) { return A < Zone.Y - 0.01f && B > Zone.X + 0.01f; }) ? 0.f : B - A;
			};
			for (int32 X = Last + 1; X < Grid.NumX; ++X)
			{
				Reach[X] = Reach[X - 1] + Length(X - 1);
			}
			for (int32 X = First - 1; X >= 0; --X)
			{
				Reach[X] = Reach[X + 1] + Length(X);
			}
			auto Current = [&](int32 X) { return Smooth[X] + Offset[X]; };
			const int32 Centre = FMath::RoundToInt(Grid.ColumnAt((Gap.MinX() + Gap.MaxX()) * 0.5f, Params.SizeX));
			// The ground at the pond (steps included) keeps room for the water above the sea.
			float Flat = FMath::Max(Current(Centre), Params.WaterLevel + FTerrainHeightField::PondMinGround - (Profile[Centre] - Smooth[Centre]));
			// Near a run-in: the nearest level from which the lane is back on its profile where the run-in ends.
			const int32 Ends[] = { FMath::Clamp(FMath::FloorToInt(Grid.ColumnAt(EndsX.X, Params.SizeX)), 0, First),
				FMath::Clamp(FMath::CeilToInt(Grid.ColumnAt(EndsX.Y, Params.SizeX)), Last, Grid.NumX - 1) };
			for (const int32 End : Ends)
			{
				Flat = FMath::Clamp(Flat, Current(End) - MaxSlope * Reach[End], Current(End) + MaxSlope * Reach[End]);
			}
			for (int32 X = Ends[0]; X <= Ends[1]; ++X)
			{
				Offset[X] = FMath::Clamp(Current(X), Flat - MaxSlope * Reach[X], Flat + MaxSlope * Reach[X]) - Smooth[X];
			}
			Level.Emplace(Grid.ColumnX(First, Params.SizeX), Grid.ColumnX(Last, Params.SizeX));
		}
		return Offset;
	}

	void ApplyCorridor(const FTerrainHeightParams& Params, const FVector2D& NoiseOffset, const FTerrainGrid& Grid,
		const FTerrainCorridor& Corridor, TArray<float>& Heights)
	{
		TArray<float> Profile;
		TArray<float> Smooth;
		BuildCorridorProfile(Params, NoiseOffset, Grid, Corridor, Profile, &Smooth);
		const bool bFarCliffMerge = !Corridor.Cliffs.IsEmpty();

		const float HalfY = Params.SizeY * 0.5f;
		const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
		const float EndX = FMath::Max(Corridor.StartX, Corridor.EndX);
		const float Low = Params.WaterLevel + FMath::Min(Corridor.MinHeight, Corridor.MaxHeight);

		const float CapDir = Corridor.CapToY >= Corridor.CapFromY ? 1.f : -1.f;
		const float CapLength = FMath::Abs(Corridor.CapToY - Corridor.CapFromY);
		const bool bFollow = Corridor.BankMode == ETerrainCorridorBankMode::FollowProfile;
		const bool bLandWidth = Corridor.bDefineLandWidth && Params.Type == ETerrainType::Island;
		// The island's coast (HeliAce island-coastline-rebuild): one outline, its distance field and one shore profile.
		FIslandShore Shore;
		if (bLandWidth)
		{
			Shore.Init(Params, Corridor, Low);
			if (Shore.IsValid())
			{
				// terrain-profile-features REQ-4 (T15b): the run-in comes from the profile without the feature steps, which go
				// on after the SmoothMin, so a feature never moves the run-ins.
				Shore.RunIn.BuildLane(Grid, Params.SizeX, Smooth);
			}
		}
		const bool bShore = Shore.IsValid();
		const TArray<float> PondOffset = PondLaneOffset(Params, Grid, Corridor, Smooth, Profile,
			bShore ? Shore.RunIn.Ends(Grid, Params.SizeX, Smooth) : FVector2D(-Params.SizeX * 0.5f, Params.SizeX * 0.5f));

		// Columns in parallel (HeliAce island-coastline-rebuild T11): a column reads the profiles and writes only its own
		// cells; the shore and run-in are read-only here.
		ParallelFor(Grid.NumX, [&](int32 X)
		{
			TArray<float> RowProfile;
			TArray<float> Column;
			const float PX = Grid.ColumnX(X, Params.SizeX);
			const float OutsideX = FMath::Max3(StartX - PX, PX - EndX, 0.f);
			// A land-width corridor shapes its island's ends itself (its coastline), so it stays in full force past EndX and,
			// since HeliAce island-back-coast, before StartX.
			const float WeightX = bLandWidth && (PX > EndX || PX < StartX) ? 1.f : FalloffWeight(OutsideX, 0.f, Corridor.Falloff);
			if (WeightX <= 0.f)
			{
				return;
			}

			// The shore at the lane centre: the lane takes its distance and widths, so it stays level across.
			const FIslandShore::FCoastPoint ShoreCentre = bShore ? Shore.LaneCentre(PX, Corridor.CenterY) : FIslandShore::FCoastPoint();

			// The profile per row: the smooth part through the run-in, then the lane's steps, or on far rows the widened steps.
			const float RunInZ = bShore ? Shore.RunIn.Envelope(PX) : 0.f;
			const float LaneRunInZ = bShore ? Shore.RunIn.Lane[X] : 0.f;
			RowProfile.SetNumUninitialized(Grid.NumY);
			for (int32 Y = 0; Y < Grid.NumY; ++Y)
			{
				const float PY = Grid.RowY(Y, HalfY * 2.f);
				const float W = bFarCliffMerge ? FarCliffBlendWeight(Corridor, PY) : 0.f;
				RowProfile[Y] = Smooth[X];
				if (bShore)
				{
					// The run-in (REQ-5): lane and far rows alike start at beach height at both tips.
					// The lane rows also keep the clear start (REQ-6); far rows blend over to the plain run-in.
					const float RowRunInZ = W > 0.f ? FMath::Lerp(LaneRunInZ, RunInZ, W) : LaneRunInZ;
					RowProfile[Y] = FIslandRunIn::SmoothMin(RowProfile[Y], RowRunInZ, FIslandRunIn::Blend);
				}
				RowProfile[Y] += W > 0.f ? FarCliffStepAt(Corridor, PX, PY, W) : Profile[X] - Smooth[X];
				if (!PondOffset.IsEmpty())
				{
					RowProfile[Y] += PondOffset[X];
				}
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
					if (bShore)
					{
						H = FMath::Lerp(H, Shore.Shape(PX, PY, H, ShoreCentre, FalloffWeight(FMath::Abs(Offset), Corridor.HalfWidth, Corridor.Falloff)), WeightX);
					}
					continue;
				}

				float Shaped = Column[Y];
				ApplySideCap(Corridor, RowProfile[Y], Offset, CapDir, CapLength, 1.f, Shaped);
				if (bShore)
				{
					Shaped = Shore.Shape(PX, PY, Shaped, ShoreCentre, FalloffWeight(FMath::Abs(Offset), Corridor.HalfWidth, Corridor.Falloff));
				}
				H = FMath::Lerp(H, Shaped, WeightX);
			}
		});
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

int32 FTerrainPondField::PondOfCell(const FTerrainGrid& Grid, int32 X, int32 Y) const
{
	if (Ponds.IsEmpty())
	{
		return INDEX_NONE;
	}
	const int32 V0 = Y * Grid.NumX + X;
	for (const int32 V : { V0, V0 + 1, V0 + Grid.NumX, V0 + Grid.NumX + 1 })
	{
		if (PondIndex[V] >= 0 && ShoreDistance[V] < 0.f)
		{
			return PondIndex[V];
		}
	}
	return INDEX_NONE;
}

bool FTerrainPondField::Touches(const FTerrainGrid& Grid, float SizeX, float SizeY, const FVector2D& P, float Radius, float ShoreMargin) const
{
	// Vertices, not a surface: a circle between them reaches at most half a cell diagonal (2.5 m cells) further.
	constexpr float HalfCellDiagonal = 180.f;
	const float Reach = Radius + HalfCellDiagonal;
	for (int32 Index = 0; Index < Ponds.Num(); ++Index)
	{
		const FPond& Pond = Ponds[Index];
		const int32 X0 = FMath::Max(Pond.Min.X, FMath::FloorToInt(Grid.ColumnAt(P.X - Reach, SizeX)));
		const int32 X1 = FMath::Min(Pond.Max.X, FMath::CeilToInt(Grid.ColumnAt(P.X + Reach, SizeX)));
		const int32 Y0 = FMath::Max(Pond.Min.Y, FMath::FloorToInt(Grid.RowAt(P.Y - Reach, SizeY)));
		const int32 Y1 = FMath::Min(Pond.Max.Y, FMath::CeilToInt(Grid.RowAt(P.Y + Reach, SizeY)));
		for (int32 Y = Y0; Y <= Y1; ++Y)
		{
			for (int32 X = X0; X <= X1; ++X)
			{
				const int32 V = Y * Grid.NumX + X;
				if (PondIndex[V] == Index && ShoreDistance[V] < ShoreMargin
					&& FVector2D::DistSquared(P, FVector2D(Grid.ColumnX(X, SizeX), Grid.RowY(Y, SizeY))) < FMath::Square(Reach))
				{
					return true;
				}
			}
		}
	}
	return false;
}

FVector2D FTerrainHeightField::PondReachY(const FTerrainWaterGap& Pond)
{
	if (Pond.Islets.IsEmpty())
	{
		const float Half = FMath::Max(Pond.HalfWidthY, 100.f);
		return FVector2D(-Half, Half);
	}
	FBox2D Box = Pond.Islets[0];
	if (!Pond.IsletShapes.IsEmpty() && Pond.IsletShapes[0].Blob.bIsValid)
	{
		Box += Pond.IsletShapes[0].Blob;
	}
	return FVector2D(Box.Min.Y, Box.Max.Y);
}

void FTerrainHeightField::Build(const FTerrainHeightParams& Params, const FTerrainGrid& Grid, TArray<float>& OutHeights, FTerrainPondField* OutPonds)
{
	OutHeights.Reset();
	if (OutPonds != nullptr)
	{
		OutPonds->Reset();
	}
	if (Params.Type == ETerrainType::WaterOnly || Grid.NumX < 2 || Grid.NumY < 2)
	{
		return;
	}

	const FVector2D NoiseOffset = MakeNoiseOffset(Params.Seed);
	const bool bApplyMask = Params.Type == ETerrainType::Island;

	OutHeights.SetNumUninitialized(Grid.NumX * Grid.NumY);
	// Rows in parallel (HeliAce island-coastline-rebuild T11): every cell is a pure function of its position.
	ParallelFor(Grid.NumY, [&](int32 Y)
	{
		for (int32 X = 0; X < Grid.NumX; ++X)
		{
			OutHeights[Y * Grid.NumX + X] = SampleBase(Params, NoiseOffset, Grid.ColumnX(X, Params.SizeX), Grid.RowY(Y, Params.SizeY), bApplyMask);
		}
	});

	for (const FTerrainCorridor& Corridor : Params.Corridors)
	{
		ApplyCorridor(Params, NoiseOffset, Grid, Corridor, OutHeights);
	}
	// After every corridor: the cliffs are shaped on the final ground, shore included.
	for (const FTerrainCorridor& Corridor : Params.Corridors)
	{
		ApplyCliffRoughness(Params, Grid, Corridor, OutHeights);
	}
	// terrain-profile-features: spires on the final ground, then the water gaps cut through everything.
	for (const FTerrainCorridor& Corridor : Params.Corridors)
	{
		ApplySpires(Params, Grid, Corridor, OutHeights);
		ApplyWaterGaps(Params, Grid, Corridor, OutHeights);
	}
	// off-lane-ponds: last, each at the level of the finished ground around it.
	FTerrainPondField LocalPonds;
	FTerrainPondField& Ponds = OutPonds != nullptr ? *OutPonds : LocalPonds;
	for (const FTerrainCorridor& Corridor : Params.Corridors)
	{
		for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
		{
			if (Gap.Shape == ETerrainWaterShape::Pond)
			{
				ApplyPond(Params, Grid, Corridor, Gap, /*bScenery*/ false, OutHeights, Ponds);
			}
		}
		for (const FTerrainWaterGap& Gap : Corridor.SceneryPonds)
		{
			ApplyPond(Params, Grid, Corridor, Gap, /*bScenery*/ true, OutHeights, Ponds);
		}
	}
	// Planned ponds, none of them kept: the field is still sized, so the caller can tell it from one never built.
	const bool bPlannedPonds = Params.Corridors.ContainsByPredicate([](const FTerrainCorridor& Corridor)
	{
		return !Corridor.SceneryPonds.IsEmpty()
			|| Corridor.WaterGaps.ContainsByPredicate([](const FTerrainWaterGap& Gap) { return Gap.Shape == ETerrainWaterShape::Pond; });
	});
	if (bPlannedPonds && Ponds.PondIndex.Num() != OutHeights.Num())
	{
		Ponds.PondIndex.Init(-1, OutHeights.Num());
		Ponds.ShoreDistance.Init(FTerrainPondField::FarFromPonds, OutHeights.Num());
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

	// Rows in parallel (HeliAce island-coastline-rebuild T11): reads Heights, writes only its own row.
	ParallelFor(Grid.NumY, [&](int32 Y)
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
	});
}

TArray<float> FTerrainHeightField::CliffColumnXs(TConstArrayView<FTerrainCorridor> Corridors)
{
	TArray<float> Xs;
	for (const FTerrainCorridor& Corridor : Corridors)
	{
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			if (CliffRoughnessOf(Corridor, Cliff) <= 0.f)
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
	if (CliffRoughnessOf(Corridor, Cliff) <= 0.f)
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
	if (CliffRoughnessOf(Corridor, Cliff) <= 0.f)
	{
		return FVector2D(Cliff.StartX, Cliff.EndX());
	}
	const FCliffZoneLayout Layout = MakeCliffZoneLayout(Corridor, Cliff);
	const float A = Layout.ToX(Layout.Us[0]);
	const float B = Layout.ToX(Layout.Us.Last());
	return FVector2D(FMath::Min(A, B), FMath::Max(A, B));
}

TArray<FVector2D> FTerrainHeightField::ExcursionZones(const FTerrainCorridor& Corridor)
{
	TArray<FVector2D> Zones;
	for (const FTerrainSpire& Spire : Corridor.Spires)
	{
		Zones.Emplace(Spire.MinX(), Spire.MaxX());
	}
	for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
	{
		Zones.Emplace(Gap.MinX(), Gap.MaxX());
	}
	return Zones;
}

FVector2D FTerrainHeightField::WaterCarveX(const FTerrainCorridor& Corridor, const FTerrainWaterGap& Gap)
{
	float Cap = 0.f;
	if (Gap.Shape == ETerrainWaterShape::Islets && Gap.CapShare > 0.f)
	{
		// The noise moves the outline toward the cap's centre at most; behind the centre only the bank is left.
		Cap = FMath::Max(WaterCapAxes(Corridor, Gap, false).X, WaterCapAxes(Corridor, Gap, true).X);
	}
	return FVector2D(Gap.MinX() - Cap, Gap.MaxX() + Cap);
}

TArray<FVector2D> FTerrainHeightField::DecorationKeepOutZones(const FTerrainCorridor& Corridor)
{
	TArray<FVector2D> Zones;
	for (const FTerrainSpire& Spire : Corridor.Spires)
	{
		Zones.Emplace(Spire.MinX(), Spire.MaxX());
	}
	for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
	{
		if (Gap.Shape == ETerrainWaterShape::Channel)
		{
			Zones.Emplace(Gap.MinX(), Gap.MaxX());
		}
	}
	return Zones;
}

FIslandCoastInfo FTerrainHeightField::IslandCoastInfo(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor,
	const FTerrainGrid& Grid)
{
	FIslandCoastInfo Info;
	if (Params.Type != ETerrainType::Island || !Corridor.bDefineLandWidth || Grid.NumX < 2)
	{
		return Info;
	}
	const FIslandCoastline Coast = FIslandCoastline::Build(Params, Corridor);
	if (!Coast.IsValid())
	{
		return Info;
	}
	FIslandRunIn RunIn;
	RunIn.Init(Params, Corridor, Coast);
	// As ApplyCorridor: the run-in sees the profile without the feature steps (terrain-profile-features T15b).
	TArray<float> Profile;
	TArray<float> Smooth;
	BuildCorridorProfile(Params, MakeNoiseOffset(Params.Seed), Grid, Corridor, Profile, &Smooth);
	RunIn.BuildLane(Grid, Params.SizeX, Smooth);
	const FVector2D Ends = RunIn.Ends(Grid, Params.SizeX, Smooth);
	Info.bValid = true;
	Info.BackTipX = RunIn.BackTipX;
	Info.FrontTipX = RunIn.FrontTipX;
	Info.RunInEndX = Ends.X;
	Info.RunInStartX = Ends.Y;
	Info.ClearEndX = RunIn.BackTipX + FIslandRunIn::ClearLength;
	Info.ClearStartX = RunIn.FrontTipX - FIslandRunIn::ClearLength;
	return Info;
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
