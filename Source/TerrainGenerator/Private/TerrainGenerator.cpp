#include "TerrainGenerator.h"

#include "Algo/AnyOf.h"
#include "AI/NavigationSystemBase.h"
#include "Components/BoxComponent.h"
#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "ProceduralMeshComponent.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	/** Adds the scope's wall-clock time to a stage of FTerrainGenerateTimings. */
	struct FStageTimer
	{
		double& Ms;
		double Start = FPlatformTime::Seconds();
		explicit FStageTimer(double& InMs) : Ms(InMs) {}
		~FStageTimer() { Ms += (FPlatformTime::Seconds() - Start) * 1000.0; }
	};

	// HeliAce findings-2026-11-10 #12 (cliff-texture-blend): the rock around a cliff fades into the ground over
	// CliffRockFadeHigh past the zone's high edge (above the lip) and CliffRockFadeLow past its low edge (below the toe),
	// each jittered +-CliffRockFadeJitter along Y, so the grass/rock edge is soft and not a straight line, like the island
	// end. Texture only (vertex colour G); geometry gets fade columns every CliffRockFadeColumnStep so the fade isn't
	// squeezed into one 10 m cell.
	constexpr float CliffRockFadeHigh = 600.f;
	constexpr float CliffRockFadeLow = 800.f;
	constexpr float CliffRockFadeJitter = 0.3f;
	constexpr float CliffRockFadeJitterWavelength = 1500.f;
	constexpr float CliffRockFadeColumnStep = 200.f;
	// The material's rock window (M_Terrain_Blend: SlopeStart 0.16, SlopeBlend 0.2, RockContrast 0.5) gives
	// rock = 2 * saturate((G - 0.16) / 0.2) - 0.5: none at G 0.21, full at G 0.31. The fade runs G across that window, so
	// the material doesn't squeeze it back into a line; the first CliffRockFadeLead of it only lifts G to the window.
	constexpr float CliffRockNoneG = 0.21f;
	constexpr float CliffRockFullG = 0.31f;
	constexpr float CliffRockFadeLead = 0.15f;

	struct FCliffRockFade
	{
		float ZoneMin = 0.f;
		float ZoneMax = 0.f;
		bool bHighAtMin = true;
		float Phase = 0.f;
	};

	TArray<FCliffRockFade> CliffRockFades(TConstArrayView<FTerrainCorridor> Corridors)
	{
		TArray<FCliffRockFade> Fades;
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			for (const FTerrainCliff& Cliff : Corridor.Cliffs)
			{
				const FVector2D Zone = FTerrainHeightField::CliffZone(Corridor, Cliff);
				FCliffRockFade& Fade = Fades.AddDefaulted_GetRef();
				Fade.ZoneMin = FMath::Min(Zone.X, Zone.Y);
				Fade.ZoneMax = FMath::Max(Zone.X, Zone.Y);
				Fade.bHighAtMin = Cliff.Rise < 0.f; // a negative Rise drops along +X: the high side is at the start
				Fade.Phase = float(GetTypeHash(FMath::RoundToInt(Cliff.StartX)) % 4096u) * 0.377f;
			}
		}
		return Fades;
	}

	/** Fade columns beside every cliff zone, CliffRockFadeColumnStep apart, out to the longest jittered fade. */
	void AddCliffRockFadeColumns(TConstArrayView<FCliffRockFade> Fades, TArray<float>& OutXs)
	{
		// None inside a neighbouring zone: only the cliff's own columns are shaped there, another one is left as a trench.
		auto Add = [&Fades, &OutXs](float X)
		{
			if (!Fades.ContainsByPredicate([X](const FCliffRockFade& Other) { return X > Other.ZoneMin && X < Other.ZoneMax; }))
			{
				OutXs.Add(X);
			}
		};
		for (const FCliffRockFade& Fade : Fades)
		{
			const float HighReach = CliffRockFadeHigh * (1.f + CliffRockFadeJitter);
			const float LowReach = CliffRockFadeLow * (1.f + CliffRockFadeJitter);
			const float MinReach = Fade.bHighAtMin ? HighReach : LowReach;
			const float MaxReach = Fade.bHighAtMin ? LowReach : HighReach;
			for (float D = CliffRockFadeColumnStep; D < MinReach + CliffRockFadeColumnStep; D += CliffRockFadeColumnStep)
			{
				Add(Fade.ZoneMin - D);
			}
			for (float D = CliffRockFadeColumnStep; D < MaxReach + CliffRockFadeColumnStep; D += CliffRockFadeColumnStep)
			{
				Add(Fade.ZoneMax + D);
			}
		}
	}

	/** Steepness (vertex colour G) the cliff rock fade asks for at (PX, PY), given the ground's own; never lower. */
	float CliffRockFadeG(TConstArrayView<FCliffRockFade> Fades, float PX, float PY, float OwnG)
	{
		float G = OwnG;
		for (const FCliffRockFade& Fade : Fades)
		{
			if (PX >= Fade.ZoneMin && PX <= Fade.ZoneMax)
			{
				G = FMath::Max(G, CliffRockFullG);
				continue;
			}
			const bool bBeforeMin = PX < Fade.ZoneMin;
			const float D = bBeforeMin ? Fade.ZoneMin - PX : PX - Fade.ZoneMax;
			const bool bHighSide = bBeforeMin == Fade.bHighAtMin;
			const float Length = (bHighSide ? CliffRockFadeHigh : CliffRockFadeLow)
				* (1.f + CliffRockFadeJitter * FMath::Clamp(FMath::PerlinNoise1D(PY / CliffRockFadeJitterWavelength + Fade.Phase + (bHighSide ? 0.f : 7.1f)), -1.f, 1.f));
			if (D >= Length)
			{
				continue;
			}
			const float E = FMath::SmoothStep(0.f, 1.f, 1.f - D / Length);
			const float Target = E < CliffRockFadeLead
				? FMath::Lerp(OwnG, CliffRockNoneG, E / CliffRockFadeLead)
				: FMath::Lerp(CliffRockNoneG, CliffRockFullG, (E - CliffRockFadeLead) / (1.f - CliffRockFadeLead));
			G = FMath::Max(G, Target);
		}
		return G;
	}
}

namespace
{
	// terrain-profile-features: spires and water-gap banks get their own grid lines (so the shapes aren't 10 m cells) and
	// rock vertex colour. Spire: columns and rows every FeatureSpireLineStep over its footprint; full rock out to
	// FeatureSpireRockShare of the base radius, fading to none at FeatureSpireRockFadeShare. Gap banks: columns every
	// FeatureBankColumnStep, full rock over the bank, fading out over CliffRockFadeLow on the land side.
	constexpr float FeatureSpireLineStep = 100.f;
	constexpr float FeatureBankColumnStep = 200.f;
	constexpr float FeatureSpireRockShare = 0.8f;
	constexpr float FeatureSpireRockFadeShare = 1.25f;
	// lane-water-features: columns and rows this far apart over a pond or an islet chain with its shore rings, cm.
	constexpr float FeatureShoreLineStep = 250.f;

	void AddFeatureColumns(TConstArrayView<FTerrainCorridor> Corridors, float LatticeStepX, float HalfX, TArray<float>& OutXs,
		TArray<FVector2D>& OutSpans)
	{
		// Pond / islet columns sit on a sub-lattice of the regular columns (every regular column among them), so the lane
		// profile and run-in, shaped on the regular columns, carry over exactly (lane-water-features REQ-8).
		auto AddOnLattice = [&OutXs, LatticeStepX, HalfX](float From, float To, float Step)
		{
			const float Sub = LatticeStepX / FMath::Max(1, FMath::CeilToInt(LatticeStepX / Step));
			for (int32 J = FMath::FloorToInt((From + HalfX) / Sub); J <= FMath::CeilToInt((To + HalfX) / Sub); ++J)
			{
				OutXs.Add(J * Sub - HalfX);
			}
		};
		auto AddEvery = [&OutXs](float From, float To, float Step)
		{
			const int32 Count = FMath::Max(1, FMath::CeilToInt((To - From) / Step));
			for (int32 K = 0; K <= Count; ++K)
			{
				OutXs.Add(FMath::Lerp(From, To, float(K) / Count));
			}
		};
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			for (const FTerrainSpire& Spire : Corridor.Spires)
			{
				AddEvery(Spire.MinX(), Spire.MaxX(), FeatureSpireLineStep);
				OutSpans.Emplace(Spire.MinX(), Spire.MaxX());
			}
			for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
			{
				if (Gap.Shape != ETerrainWaterShape::Channel)
				{
					const FVector2D Carve = FTerrainHeightField::WaterCarveX(Corridor, Gap);
					if (LatticeStepX > 0.f)
					{
						AddOnLattice(Carve.X, Carve.Y, FeatureShoreLineStep);
					}
					else
					{
						AddEvery(Carve.X, Carve.Y, FeatureShoreLineStep);
					}
					OutSpans.Emplace(Carve.X, Carve.Y);
					continue;
				}
				AddEvery(Gap.MinX(), Gap.StartX, FeatureBankColumnStep);
				AddEvery(Gap.EndX(), Gap.MaxX(), FeatureBankColumnStep);
				OutSpans.Emplace(Gap.MinX(), Gap.StartX);
				OutSpans.Emplace(Gap.EndX(), Gap.MaxX());
			}
			for (const FTerrainWaterGap& Pond : Corridor.SceneryPonds)
			{
				if (LatticeStepX > 0.f)
				{
					AddOnLattice(Pond.MinX(), Pond.MaxX(), FeatureShoreLineStep);
				}
				else
				{
					AddEvery(Pond.MinX(), Pond.MaxX(), FeatureShoreLineStep);
				}
				OutSpans.Emplace(Pond.MinX(), Pond.MaxX());
			}
		}
	}

	/** Rows every FeatureSpireLineStep across each spire's footprint, added to the grid's explicit rows. */
	void AddSpireRows(TConstArrayView<FTerrainCorridor> Corridors, float SizeY, bool bKeepLaneEdgeRows, FTerrainGrid& Grid)
	{
		const float HalfY = SizeY * 0.5f;
		TArray<float> Added;
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			for (const FTerrainSpire& Spire : Corridor.Spires)
			{
				const float Reach = FMath::Max(Spire.BaseRadius, 100.f) * FMath::Max(Spire.YSquash, 0.25f);
				const int32 Count = FMath::Max(1, FMath::CeilToInt(2.f * Reach / FeatureSpireLineStep));
				for (int32 K = 0; K <= Count; ++K)
				{
					const float FromStart = Corridor.CenterY - Reach + 2.f * Reach * K / Count + HalfY;
					if (FromStart > 0.f && FromStart < SizeY)
					{
						Added.Add(FromStart);
					}
				}
			}
			// lane-water-features: rows every FeatureShoreLineStep across the islets' reach, shore rings included.
			for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
			{
				TArray<FVector2D, TInlineAllocator<8>> Reaches;
				if (Gap.Shape == ETerrainWaterShape::Islets)
				{
					// One reach over every islet and its blob, so all islets share the same rows.
					FVector2D Reach(0.f, 0.f);
					for (int32 Index = 0; Index < Gap.Islets.Num(); ++Index)
					{
						FBox2D Islet = Gap.Islets[Index];
						if (Gap.IsletShapes.IsValidIndex(Index) && Gap.IsletShapes[Index].Blob.bIsValid)
						{
							Islet += Gap.IsletShapes[Index].Blob;
						}
						Reach.X = FMath::Min(Reach.X, Islet.Min.Y - Gap.BankRun);
						Reach.Y = FMath::Max(Reach.Y, Islet.Max.Y + Gap.BankRun);
					}
					if (Reach.Y > Reach.X)
					{
						Reaches.Add(Reach);
					}
				}
				for (const FVector2D& Reach : Reaches)
				{
					const int32 Count = FMath::Max(1, FMath::CeilToInt((Reach.Y - Reach.X) / FeatureShoreLineStep));
					for (int32 K = 0; K <= Count; ++K)
					{
						const float FromStart = Corridor.CenterY + FMath::Lerp(Reach.X, Reach.Y, float(K) / Count) + HalfY;
						if (FromStart > 0.f && FromStart < SizeY && !Added.ContainsByPredicate([FromStart](float A) { return FMath::Abs(A - FromStart) < FeatureShoreLineStep * 0.4f; }))
						{
							Added.Add(FromStart);
						}
					}
				}
			}
			// off-lane-ponds: rows over every pond and its banks on a sub-lattice of the regular rows, so ponds side by side
			// share theirs instead of each adding its own.
			const float RowStep = Grid.StepY > 0.f ? Grid.StepY / FMath::Max(1, FMath::CeilToInt(Grid.StepY / FeatureShoreLineStep)) : FeatureShoreLineStep;
			auto AddPondRows = [&](const FTerrainWaterGap& Pond)
			{
				const FVector2D Reach = FTerrainHeightField::PondReachY(Pond) + FVector2D(-Pond.BankRun, Pond.BankRun);
				const int32 Last = FMath::CeilToInt((Corridor.CenterY + Reach.Y + HalfY) / RowStep);
				for (int32 J = FMath::FloorToInt((Corridor.CenterY + Reach.X + HalfY) / RowStep); J <= Last; ++J)
				{
					const float FromStart = J * RowStep;
					if (FromStart > 0.f && FromStart < SizeY && !Added.ContainsByPredicate([FromStart, RowStep](float A) { return FMath::Abs(A - FromStart) < RowStep * 0.4f; }))
					{
						Added.Add(FromStart);
					}
				}
			};
			for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
			{
				if (Gap.Shape == ETerrainWaterShape::Pond)
				{
					AddPondRows(Gap);
				}
			}
			for (const FTerrainWaterGap& Pond : Corridor.SceneryPonds)
			{
				AddPondRows(Pond);
			}
		}
		if (Added.IsEmpty() || Grid.NumY < 2)
		{
			return;
		}
		if (bKeepLaneEdgeRows)
		{
			// The lane edges as rows of their own, the added rows that crowd them go: the bank starts at the edge.
			for (const FTerrainCorridor& Corridor : Corridors)
			{
				for (const float Edge : { Corridor.CenterY - Corridor.HalfWidth + HalfY, Corridor.CenterY + Corridor.HalfWidth + HalfY })
				{
					if (Edge > 0.f && Edge < SizeY)
					{
						Added.RemoveAll([Edge](float A) { return FMath::Abs(A - Edge) < FeatureSpireLineStep * 0.4f; });
						Added.Add(Edge);
					}
				}
			}
		}
		TArray<float> All = Grid.Rows;
		if (All.IsEmpty())
		{
			for (int32 Y = 0; Y < Grid.NumY; ++Y)
			{
				All.Add(Y * Grid.StepY);
			}
		}
		// Existing rows closer than 40% of a line step to an added one go, so no sliver cells.
		All.RemoveAll([&Added](float Row)
		{
			return Algo::AnyOf(Added, [Row](float A) { return FMath::Abs(Row - A) < FeatureSpireLineStep * 0.4f; });
		});
		All.Append(Added);
		All.Sort();
		Grid.Rows.Reset(All.Num());
		for (const float Row : All)
		{
			if (Grid.Rows.IsEmpty() || Row - Grid.Rows.Last() > 0.01f)
			{
				Grid.Rows.Add(Row);
			}
		}
		// The mesh edges always stay.
		Grid.Rows[0] = 0.f;
		if (Grid.Rows.Last() < SizeY - 0.01f)
		{
			Grid.Rows.Add(SizeY);
		}
		Grid.NumY = Grid.Rows.Num();
	}

	/** Steepness (vertex colour G) the spires and water-gap banks ask for at (PX, PY); never lower than OwnG. */
	float FeatureRockG(TConstArrayView<FTerrainCorridor> Corridors, float PX, float PY, float OwnG)
	{
		float E = 0.f;
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			for (const FTerrainSpire& Spire : Corridor.Spires)
			{
				const float Base = FMath::Max(Spire.BaseRadius, 100.f);
				const float D = FMath::Sqrt(FMath::Square(PX - Spire.X) + FMath::Square((PY - Corridor.CenterY) / FMath::Max(Spire.YSquash, 0.25f)));
				E = FMath::Max(E, 1.f - FMath::SmoothStep(Base * FeatureSpireRockShare, Base * FeatureSpireRockFadeShare, D));
			}
			for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
			{
				// lane-water-features: ponds and islets take sand/grass/rock from height and steepness, like the main coast.
				if (Gap.Shape != ETerrainWaterShape::Channel)
				{
					continue;
				}
				const float Past = FMath::Max(Gap.MinX() - PX, PX - Gap.MaxX());
				E = FMath::Max(E, 1.f - FMath::SmoothStep(0.f, CliffRockFadeLow, Past));
			}
		}
		return E <= 0.f ? OwnG : FMath::Max(OwnG, FMath::Lerp(FMath::Max(OwnG, CliffRockNoneG), CliffRockFullG, E));
	}

	// WaterFloor box thickness, cm. Its top face sits at WaterLevel.
	constexpr float WaterFloorThickness = 100.f;

	// Fine end of the grid (MakeGrid): column spacing, and the longest stretch past a land-width corridor's end it covers, cm.
	// HeliAce island-back-coast: 250 -> 500 cm, the coarsest step whose coast showed no polygon edges in PIE (1000 did),
	// with the per-cell diagonal; it keeps the wider ends' vertex count (generation time) down.
	constexpr float EndDetailCellSizeX = 500.f;
	constexpr float MaxEndDetailLength = 24000.f;
	// Fine start (HeliAce island-back-coast): columns EndDetailCellSizeX apart from this far before a land-width
	// corridor's StartX (its short rounded start, beach and shelf) to StartDetailInland past it, cm.
	constexpr float StartDetailLength = 4000.f;
	constexpr float StartDetailInland = 1000.f;

	// Shore mask (specs/*-water-surface-and-splash REQ-3): texels along the longer ground side, the depth span, cm, the
	// mask covers, and how far of it, cm, lies above the water (land kept signed). The water material reads it through the
	// ShoreMask / ShoreMaskBounds / ShoreMaskDepthRange / ShoreMaskDepthOffset parameters:
	// depth = (1 - mask) * Range - Offset.
	// water-material-mobile T6: land used to be clamped to depth 0 before the bilinear filter, which moved the mask's
	// waterline up to a texel out to sea; mobile (no scene depth) then showed the mesh's waterline as a hard,
	// triangle-shaped edge. Signed land heights put the filtered zero line on the real waterline.
	constexpr int32 ShoreMaskMaxTexels = 512;
	constexpr float ShoreMaskLandRange = 200.f;
	constexpr float ShoreMaskDepthRange = 1000.f + ShoreMaskLandRange;

	uint8 ShoreMaskTexel(float Depth)
	{
		return static_cast<uint8>(FMath::RoundToInt(255.f * (1.f - FMath::Clamp((Depth + ShoreMaskLandRange) / ShoreMaskDepthRange, 0.f, 1.f))));
	}

	UTexture2D* MakeShoreMaskTexture(int32 Width, int32 Height, const TArray<uint8>& Pixels)
	{
		UTexture2D* Mask = UTexture2D::CreateTransient(Width, Height, PF_G8, NAME_None, Pixels);
		if (Mask)
		{
			Mask->SRGB = false;
			Mask->Filter = TF_Bilinear;
			Mask->AddressX = TA_Clamp;
			Mask->AddressY = TA_Clamp;
			Mask->UpdateResource();
		}
		return Mask;
	}

	/** A transient instance of the water material reading Mask over the world rectangle at Min, Size. */
	UMaterialInstanceDynamic* MakeWaterInstance(UMaterialInterface* Material, UObject* Outer, UTexture2D* Mask, const FVector2D& Min, const FVector2D& Size)
	{
		UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Material, Outer);
		Instance->SetFlags(RF_Transient);
		Instance->SetTextureParameterValue(TEXT("ShoreMask"), Mask);
		Instance->SetVectorParameterValue(TEXT("ShoreMaskBounds"), FLinearColor(Min.X, Min.Y, 1.f / Size.X, 1.f / Size.Y));
		Instance->SetScalarParameterValue(TEXT("ShoreMaskDepthRange"), ShoreMaskDepthRange);
		Instance->SetScalarParameterValue(TEXT("ShoreMaskDepthOffset"), ShoreMaskLandRange);
		return Instance;
	}

	/**
	 * G8 mask over the ground rectangle: 1 - (depth + ShoreMaskLandRange) / ShoreMaskDepthRange, where depth is the
	 * water above the ground (negative on land, down to -ShoreMaskLandRange; 0 in deep water). The ground slopes into
	 * the sea, so depth stands in for the distance to the shore. The outer texel ring is 0 so the clamped sampler reads
	 * deep water past the ground.
	 */
	UTexture2D* BakeShoreMask(const TArray<float>& Heights, const FTerrainGrid& Grid, float SizeX, float SizeY, float WaterLevel)
	{
		const float Texel = FMath::Max(SizeX, SizeY) / ShoreMaskMaxTexels;
		const int32 Width = FMath::Clamp(FMath::CeilToInt(SizeX / Texel), 4, ShoreMaskMaxTexels);
		const int32 Height = FMath::Clamp(FMath::CeilToInt(SizeY / Texel), 4, ShoreMaskMaxTexels);

		TArray<uint8> Pixels;
		Pixels.SetNumZeroed(Width * Height);
		for (int32 Y = 1; Y < Height - 1; ++Y)
		{
			const float LocalY = -SizeY * 0.5f + (Y + 0.5f) * SizeY / Height;
			for (int32 X = 1; X < Width - 1; ++X)
			{
				const float LocalX = -SizeX * 0.5f + (X + 0.5f) * SizeX / Width;
				const float Depth = WaterLevel - FTerrainHeightField::SampleGrid(Heights, Grid, SizeX, SizeY, LocalX, LocalY);
				Pixels[Y * Width + X] = ShoreMaskTexel(Depth);
			}
		}
		return MakeShoreMaskTexture(Width, Height, Pixels);
	}

	// off-lane-ponds REQ-4: beach this close to a pond's waterline is wet: nothing stands on it, cm.
	constexpr float PondWetShore = 100.f;

	// Pond mask texel, cm, and its most texels along a side.
	constexpr float PondMaskTexel = 100.f;
	constexpr int32 PondMaskMaxTexels = 128;
	/** The mask's drop past the shelf, cm along the ground per cm of depth. */
	constexpr float PondMaskDropRun = 1.5f;

	/**
	 * off-lane-ponds: the same mask for one pond over its vertex range (local Min, Size), from the distance to its
	 * waterline instead of the ground: the shore profile's beach and shelf, then a drop to the full depth range, so a pond
	 * reads as deep water however shallow its bed had to stay.
	 */
	UTexture2D* BakePondMask(const FTerrainPondField& Ponds, int32 Index, const FTerrainGrid& Grid, float SizeX, float SizeY, const FVector2D& Min, const FVector2D& Size)
	{
		constexpr float ShelfDepth = 100.f;
		const FTerrainPondField::FPond& Pond = Ponds.Ponds[Index];
		const int32 Width = FMath::Clamp(FMath::CeilToInt(Size.X / PondMaskTexel), 4, PondMaskMaxTexels);
		const int32 Height = FMath::Clamp(FMath::CeilToInt(Size.Y / PondMaskTexel), 4, PondMaskMaxTexels);
		// Ground outside the shore ring counts as its outer edge: no jump to interpolate across.
		auto ShoreAt = [&](int32 X, int32 Y)
		{
			const int32 V = Y * Grid.NumX + X;
			return Ponds.PondIndex[V] == Index ? FMath::Min(Ponds.ShoreDistance[V], Pond.BankRun) : Pond.BankRun;
		};
		TArray<uint8> Pixels;
		Pixels.SetNumUninitialized(Width * Height);
		for (int32 Y = 0; Y < Height; ++Y)
		{
			const float FY = Grid.RowAt(Min.Y + (Y + 0.5f) * Size.Y / Height, SizeY);
			const int32 Y0 = FMath::Clamp(FMath::FloorToInt(FY), 0, Grid.NumY - 2);
			for (int32 X = 0; X < Width; ++X)
			{
				const float FX = Grid.ColumnAt(Min.X + (X + 0.5f) * Size.X / Width, SizeX);
				const int32 X0 = FMath::Clamp(FMath::FloorToInt(FX), 0, Grid.NumX - 2);
				const float S = FMath::BiLerp(ShoreAt(X0, Y0), ShoreAt(X0 + 1, Y0), ShoreAt(X0, Y0 + 1), ShoreAt(X0 + 1, Y0 + 1), FX - X0, FY - Y0);
				float Depth;
				if (S >= 0.f)
				{
					Depth = -Pond.BeachHeight * S / FMath::Max(Pond.BeachRun, 1.f);
				}
				else
				{
					Depth = -S < Pond.ShelfRun ? ShelfDepth * -S / Pond.ShelfRun : ShelfDepth + (-S - Pond.ShelfRun) / PondMaskDropRun;
				}
				Pixels[Y * Width + X] = ShoreMaskTexel(Depth);
			}
		}
		return MakeShoreMaskTexture(Width, Height, Pixels);
	}

	/** Water a corridor's Ponds field must cover: any lane or scenery pond. */
	bool HasPondShapes(TConstArrayView<FTerrainCorridor> Corridors)
	{
		return Algo::AnyOf(Corridors, [](const FTerrainCorridor& Corridor)
		{
			return !Corridor.SceneryPonds.IsEmpty()
				|| Corridor.WaterGaps.ContainsByPredicate([](const FTerrainWaterGap& Gap) { return Gap.Shape == ETerrainWaterShape::Pond; });
		});
	}
}

ATerrainGenerator::ATerrainGenerator()
{
	PrimaryActorTick.bCanEverTick = false;

	Ground = CreateDefaultSubobject<UProceduralMeshComponent>(TEXT("Ground"));
	if (!Ground)
	{
		return;
	}

	Ground->bUseAsyncCooking = true;
	Ground->SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
	RootComponent = Ground;

	Water = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Water"));
	if (!Water)
	{
		return;
	}

	Water->SetupAttachment(Ground);
	Water->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
	Water->SetCanEverAffectNavigation(false);
	Water->CastShadow = false;

	static ConstructorHelpers::FObjectFinder<UStaticMesh> PlaneMesh(TEXT("/Engine/BasicShapes/Plane.Plane"));
	if (PlaneMesh.Succeeded())
	{
		Water->SetStaticMesh(PlaneMesh.Object);
	}

	// Same profile as Ground, so water and land can't drift apart: anything that treats WorldStatic as ground
	// (ram damage, ground traces, projectile impacts) treats the water surface the same way.
	WaterFloor = CreateDefaultSubobject<UBoxComponent>(TEXT("WaterFloor"));
	if (!WaterFloor)
	{
		return;
	}

	WaterFloor->SetupAttachment(Ground);
	WaterFloor->SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
	WaterFloor->SetGenerateOverlapEvents(false);
	WaterFloor->SetCanEverAffectNavigation(false);
	WaterFloor->SetHiddenInGame(true);
	// UWaterHitLibrary::WaterTag (ModularWeaponSystem): splashes and water impacts check this tag
	// (HeliAce specs/implementing-water-surface-and-splash REQ-5). TerrainGenerator doesn't depend on that plugin.
	WaterFloor->ComponentTags.AddUnique(TEXT("Water"));
}

void ATerrainGenerator::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	if (!bGenerateOnConstruction)
	{
		return;
	}

	// Ground and water only: decoration components are created on demand (Generate / GenerateDecorations buttons),
	// not from construction, which reruns on every drag.
	BuildGroundMesh();
	UpdateWater();
}

void ATerrainGenerator::BeginPlay()
{
	Super::BeginPlay();

	if (bRandomSeedOnBeginPlay)
	{
		Seed = FMath::Rand();
		Generate();
	}
	else if (TerrainType != ETerrainType::WaterOnly && (Heights.Num() != NumX * NumY || NumX < 2))
	{
		Generate();
	}
	else
	{
		// Saved terrains: the water's shore mask is transient, so build it from the saved heights.
		UpdateWater();
	}
	SpawnStream.Initialize(Seed);
}

#if WITH_EDITOR
void ATerrainGenerator::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ATerrainGenerator, TerrainType))
	{
		ApplyTypeDefaults();
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}
#endif

void ATerrainGenerator::ApplyTypeDefaults()
{
	switch (TerrainType)
	{
	case ETerrainType::Island:
		MinLandHeight = -20.f;
		bWater = true;
		break;
	case ETerrainType::Continent:
		MinLandHeight = -1000.f;
		bWater = false;
		break;
	case ETerrainType::WaterOnly:
		bWater = true;
		break;
	}
}

FTerrainHeightParams ATerrainGenerator::MakeHeightParams() const
{
	FTerrainHeightParams Params;
	Params.Type = TerrainType;
	Params.SizeX = SizeX;
	Params.SizeY = SizeY;
	Params.MaxHeight = MaxHeight;
	Params.MinLandHeight = MinLandHeight;
	Params.Seed = Seed;
	Params.NoiseScale = NoiseScale;
	Params.Octaves = Octaves;
	Params.Persistence = Persistence;
	Params.Lacunarity = Lacunarity;
	Params.Flatness = Flatness;
	Params.RidgeWeight = RidgeWeight;
	Params.RidgeStart = RidgeStart;
	Params.ShoreWidth = ShoreWidth;
	Params.SeaDepth = SeaDepth;
	Params.CoastlineNoise = CoastlineNoise;
	Params.NoiseOriginY = NoiseOriginY;
	Params.NoiseOriginX = NoiseOriginX;
	Params.WaterLevel = WaterLevel;
	Params.Corridors = Corridors;
	return Params;
}

FTerrainGrid ATerrainGenerator::MakeGrid() const
{
	float EndDetailLength = 0.f;
	if (TerrainType == ETerrainType::Island)
	{
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			const float Length = SizeX * 0.5f - FMath::Max(Corridor.StartX, Corridor.EndX);
			if (Corridor.bDefineLandWidth && Length > 0.f && Length <= MaxEndDetailLength)
			{
				EndDetailLength = FMath::Max(EndDetailLength, Length);
			}
		}
	}
	FTerrainGrid Grid = FTerrainGrid::Make(SizeX, SizeY, CellSizeX > 0.f ? CellSizeX : CellSize, CellSizeY > 0.f ? CellSizeY : CellSize,
		EndDetailLength, EndDetailCellSizeX);
	// A cliff face is exactly one cell, with columns on both edges; a rough cliff's zone has its own columns only.
	// Plus the rock fade's columns beside each zone (#12), so the soft texture edge isn't one 10 m cell.
	TArray<float> ColumnXs = FTerrainHeightField::CliffColumnXs(Corridors);
	AddCliffRockFadeColumns(CliffRockFades(Corridors), ColumnXs);
	Grid.InsertColumns(ColumnXs, SizeX, 100.f, FTerrainHeightField::CliffZoneSpans(Corridors));
	// terrain-profile-features: spires and water-gap banks, each span's own columns only.
	{
		TArray<float> FeatureXs;
		TArray<FVector2D> FeatureSpans;
		AddFeatureColumns(Corridors, Grid.StepX, SizeX * 0.5f, FeatureXs, FeatureSpans);
		if (!FeatureXs.IsEmpty())
		{
			Grid.InsertColumns(FeatureXs, SizeX, FMath::Min(FeatureSpireLineStep, FeatureBankColumnStep) * 0.4f, FeatureSpans);
		}
	}
	// The island's rounded start gets fine columns too, so its coast is smooth (HeliAce island-back-coast REQ-2).
	if (TerrainType == ETerrainType::Island)
	{
		TArray<float> StartXs;
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
			if (Corridor.bDefineLandWidth && StartX > -SizeX * 0.5f)
			{
				const float From = FMath::Max(StartX - StartDetailLength, -SizeX * 0.5f + EndDetailCellSizeX);
				for (float X = From; X <= StartX + StartDetailInland; X += EndDetailCellSizeX)
				{
					StartXs.Add(X);
				}
			}
		}
		if (!StartXs.IsEmpty())
		{
			// A clear span outside the grid switches off InsertColumns' cliff-pair rule (columns between pairs go).
			const FVector2D NoSpan(SizeX, SizeX);
			Grid.InsertColumns(StartXs, SizeX, EndDetailCellSizeX * 0.4f, MakeArrayView(&NoSpan, 1));
		}
	}
	// Fewer rows on background ground (lane-ground-dressing T29).
	if (CoarseCellSizeY > Grid.StepY && Corridors.IsValidIndex(DecorationCorridorIndex))
	{
		const FTerrainCorridor& Lane = Corridors[DecorationCorridorIndex];
		// The land-width edges stay rows: the lane check samples them exactly (dry minimum).
		TArray<float> KeepYs;
		if (Lane.bDefineLandWidth)
		{
			const float MinusEdge = Lane.CenterY - Lane.LandMinusY;
			const float PlusEdge = Lane.CenterY + Lane.LandPlusY;
			KeepYs.Add(MinusEdge);
			KeepYs.Add(PlusEdge);
			// Finding #77: the shore (beach, shelf, drop to the seabed) keeps every row from a bit inside the land edge out to
			// the mesh border, or the drop is one long 15 m triangle whose straight edge shows through the water.
			constexpr float ShoreFineInland = 1000.f;
			const float HalfY = SizeY * 0.5f;
			for (float Y = -HalfY; Y <= HalfY + UE_KINDA_SMALL_NUMBER; Y += Grid.StepY)
			{
				if (Y <= MinusEdge + ShoreFineInland || Y >= PlusEdge - ShoreFineInland)
				{
					KeepYs.Add(Y);
				}
			}
		}
		Grid.ThinRows(Lane.CenterY - FineRowsMinusY, Lane.CenterY + FineRowsPlusY, FMath::RoundToInt(CoarseCellSizeY / Grid.StepY), SizeY,
			KeepYs);
	}
	AddSpireRows(Corridors, SizeY, bKeepLaneEdgeRows, Grid);
	return Grid;
}

uint32 ATerrainGenerator::MakeGridKey() const
{
	uint32 Key = HashCombine(GetTypeHash(SizeX), GetTypeHash(SizeY));
	for (const float Value : { CellSize, CellSizeX, CellSizeY, StepX, StepY, CoarseCellSizeY, FineRowsMinusY, FineRowsPlusY })
	{
		Key = HashCombine(Key, GetTypeHash(Value));
	}
	Key = HashCombine(Key, HashCombine(GetTypeHash(NumX), GetTypeHash(NumY)));
	Key = HashCombine(Key, HashCombine(GetTypeHash(static_cast<uint8>(TerrainType)), GetTypeHash(DecorationCorridorIndex)));
	Key = HashCombine(Key, GetTypeHash(bKeepLaneEdgeRows));
	for (const FTerrainCorridor& Corridor : Corridors)
	{
		Key = HashCombine(Key, HashCombine(GetTypeHash(Corridor.StartX), GetTypeHash(Corridor.EndX)));
		Key = HashCombine(Key, GetTypeHash(Corridor.CenterY));
		Key = HashCombine(Key, GetTypeHash(Corridor.bDefineLandWidth));
		Key = HashCombine(Key, HashCombine(GetTypeHash(Corridor.CliffRoughness > 0.f), HashCombine(GetTypeHash(Corridor.CliffLipDepth),
			GetTypeHash(Corridor.CliffToeDepth))));
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			Key = HashCombine(Key, HashCombine(GetTypeHash(Cliff.StartX), HashCombine(GetTypeHash(Cliff.Run), GetTypeHash(Cliff.Rise))));
			Key = HashCombine(Key, GetTypeHash(Cliff.RoughnessScale));
		}
		for (const FTerrainSpire& Spire : Corridor.Spires)
		{
			Key = HashCombine(Key, HashCombine(GetTypeHash(Spire.X), HashCombine(GetTypeHash(Spire.BaseRadius), GetTypeHash(Spire.YSquash))));
		}
		auto AddGap = [&Key, &Corridor](const FTerrainWaterGap& Gap)
		{
			Key = HashCombine(Key, HashCombine(GetTypeHash(Gap.StartX), HashCombine(GetTypeHash(Gap.Width), GetTypeHash(Gap.BankRun))));
			Key = HashCombine(Key, HashCombine(GetTypeHash(uint8(Gap.Shape)), GetTypeHash(Gap.HalfWidthY)));
			for (const FBox2D& Islet : Gap.Islets)
			{
				Key = HashCombine(Key, HashCombine(GetTypeHash(Islet.Min), GetTypeHash(Islet.Max)));
			}
			for (const FTerrainIsletShape& Shape : Gap.IsletShapes)
			{
				Key = HashCombine(Key, HashCombine(GetTypeHash(Shape.Blob.Min), GetTypeHash(Shape.Blob.Max)));
			}
			// The caps' length, and with it the shore columns' range, follows the land width.
			Key = HashCombine(Key, HashCombine(GetTypeHash(Gap.CapShare), HashCombine(GetTypeHash(Corridor.LandPlusY), GetTypeHash(Corridor.LandMinusY))));
		};
		for (const FTerrainWaterGap& Gap : Corridor.WaterGaps)
		{
			AddGap(Gap);
		}
		Key = HashCombine(Key, GetTypeHash(Corridor.SceneryPonds.Num()));
		for (const FTerrainWaterGap& Pond : Corridor.SceneryPonds)
		{
			AddGap(Pond);
		}
	}
	return Key;
}

const FTerrainGrid& ATerrainGenerator::GetGrid() const
{
	const uint32 Key = MakeGridKey();
	if (bHasCachedGrid && CachedGridKey == Key)
	{
		return CachedGrid;
	}
	const FTerrainGrid Grid = MakeGrid();
	CachedGrid = Grid.NumX == NumX && Grid.NumY == NumY ? Grid : FTerrainGrid{ NumX, NumY, StepX, StepY };
	CachedGridKey = Key;
	bHasCachedGrid = true;
	return CachedGrid;
}

void ATerrainGenerator::Generate()
{
	GenerateGround();
	GenerateDecorations();
}

void ATerrainGenerator::GenerateGround()
{
	GenerateTimings = FTerrainGenerateTimings();
	// GenerateDecorations() ends with the ground darkness, contact patches included (lane-ground-dressing T23).
	BuildGroundMesh(/*bUpdateDarkness*/ false);
	UpdateWater();
}

void ATerrainGenerator::GenerateGround(TArray<float>&& PrebuiltHeights, FTerrainPondField&& PrebuiltPonds)
{
	GenerateTimings = FTerrainGenerateTimings();
	BuildGroundMesh(/*bUpdateDarkness*/ false, &PrebuiltHeights, &PrebuiltPonds);
	UpdateWater();
}

bool ATerrainGenerator::HasGroundCollision() const
{
	if (Ground == nullptr || Ground->GetNumSections() == 0)
	{
		return true;
	}
	// Until an async cook finishes, the component has no collision shapes and the trace misses.
	const FVector Centre = GetActorLocation();
	auto IsCooked = [](UProceduralMeshComponent& Component, const FVector& Through)
	{
		FHitResult Hit;
		return Component.LineTraceComponent(Hit, Through + FVector(0.f, 0.f, 1.0e6f), Through - FVector(0.f, 0.f, 1.0e6f),
			FCollisionQueryParams(SCENE_QUERY_STAT(TerrainGroundCollisionReady)));
	};
	for (int32 Index = 0; Index < PondSurfaces.Num() && Ponds.Ponds.IsValidIndex(Index); ++Index)
	{
		if (IsValid(PondSurfaces[Index]) && !IsCooked(*PondSurfaces[Index], Centre + FVector(Ponds.Ponds[Index].Centre, 0.f)))
		{
			return false;
		}
	}
	return IsCooked(*Ground, Centre);
}

void ATerrainGenerator::BuildGroundMesh(bool bUpdateDarkness, TArray<float>* PrebuiltHeights, FTerrainPondField* PrebuiltPonds)
{
	SpawnStream.Initialize(Seed);
	Ground->bUseAsyncCooking = bAsyncCollisionCooking;
	Ground->ClearAllMeshSections();

	if (TerrainType == ETerrainType::WaterOnly)
	{
		Heights.Reset();
		Ponds.Reset();
		NumX = NumY = 0;
		StepX = StepY = 0.f;
		return;
	}

	const FTerrainGrid Grid = MakeGrid();
	NumX = Grid.NumX;
	NumY = Grid.NumY;
	StepX = Grid.StepX;
	StepY = Grid.StepY;
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TerrainGenerator_HeightField);
		FStageTimer Timer(GenerateTimings.HeightFieldMs);
		const int32 NumHeights = Grid.NumX * Grid.NumY;
		// Ponds whose field didn't come along would be dry holes: build again.
		const bool bPondsMatch = !HasPondShapes(Corridors) || (PrebuiltPonds != nullptr && PrebuiltPonds->PondIndex.Num() == NumHeights);
		if (PrebuiltHeights != nullptr && PrebuiltHeights->Num() == NumHeights && bPondsMatch)
		{
			Heights = MoveTemp(*PrebuiltHeights);
			Ponds.Reset();
			if (PrebuiltPonds != nullptr && PrebuiltPonds->PondIndex.Num() == NumHeights)
			{
				Ponds = MoveTemp(*PrebuiltPonds);
			}
		}
		else
		{
			FTerrainHeightField::Build(MakeHeightParams(), Grid, Heights, &Ponds);
		}
	}
	const double ArraysStart = FPlatformTime::Seconds();

	const int32 NumVerts = NumX * NumY;
	TArray<FVector> Vertices;
	TArray<FVector> Normals;
	TArray<FVector2D> UV0;
	TArray<FLinearColor> Colors;
	TArray<FProcMeshTangent> Tangents;
	TArray<int32> Triangles;
	Vertices.Reserve(NumVerts);
	Normals.Reserve(NumVerts);
	UV0.Reserve(NumVerts);
	Colors.Reserve(NumVerts);
	Tangents.Reserve(NumVerts);
	Triangles.Reserve((NumX - 1) * (NumY - 1) * 6);

	auto H = [this](int32 X, int32 Y) { return Heights[Y * NumX + X]; };
	const FTerrainCorridor* PathCorridor = Corridors.IsValidIndex(PathCorridorIndex) ? &Corridors[PathCorridorIndex] : nullptr;

	// Columns on a cliff face's edge and the side of their flat neighbour (-1 / +1, 0 = not a cliff column). Their
	// steepness (vertex colour G) comes from that flat side, so the rock layer doesn't bleed a cell into the flat ground;
	// the face itself gets its rock from the material (geometric normal). A rough cliff's zone (CliffZone) counts as the
	// face: its outer columns take the flat side, and the columns inside it the face's mean steepness (CliffZoneSteep,
	// < 0 = none), so ledges and the broken lip stay rock too.
	TArray<int8> CliffSide;
	CliffSide.Init(0, NumX);
	// Finding #74: across the lip and the toe the zone's rock eases out (CliffZoneRamp, 1 on the face, toward 0 at the outer
	// columns), with a per-row jitter so the grass/rock boundary isn't a straight line.
	TArray<float> CliffZoneSteep;
	CliffZoneSteep.Init(-1.f, NumX);
	TArray<float> CliffZoneRamp;
	CliffZoneRamp.Init(1.f, NumX);
	TArray<float> RampXs;
	TArray<float> Ramps;
	constexpr float CliffRampJitter = 0.25f;
	for (const FTerrainCorridor& Corridor : Corridors)
	{
		for (const FTerrainCliff& Cliff : Corridor.Cliffs)
		{
			const FVector2D Zone = FTerrainHeightField::CliffZone(Corridor, Cliff);
			const int32 Top = Grid.FindColumn(Zone.X, SizeX);
			const int32 Bottom = Grid.FindColumn(Zone.Y, SizeX);
			if (Top != INDEX_NONE && Top > 0)
			{
				CliffSide[Top] = -1;
			}
			if (Bottom != INDEX_NONE && Bottom < NumX - 1)
			{
				CliffSide[Bottom] = 1;
			}
			if (Top != INDEX_NONE && Bottom != INDEX_NONE)
			{
				const float Steep = 1.f - FMath::Cos(FMath::Atan(FMath::Abs(Cliff.Rise) / FMath::Max(Cliff.Run, 1.f)));
				FTerrainHeightField::CliffZoneRockRamp(Corridor, Cliff, RampXs, Ramps);
				for (int32 K = 0; K < RampXs.Num(); ++K)
				{
					const int32 X = Grid.FindColumn(RampXs[K], SizeX);
					if (X > Top && X < Bottom)
					{
						CliffZoneSteep[X] = Steep;
						CliffZoneRamp[X] = Ramps[K];
					}
				}
			}
		}
	}

	// Around a spire: the vertex's offset from the spire's centre line (0,0 elsewhere), for the material to wrap the side rock
	// around it with its one seam at the back (-Y, away from the camera). Interpolates without a seam of its own.
	TArray<FVector2D> SpireUV;
	if (Algo::AnyOf(Corridors, [](const FTerrainCorridor& Corridor) { return !Corridor.Spires.IsEmpty(); }))
	{
		constexpr float SpireUVMargin = 300.f; // past the foot, so no side triangle mixes in a (0,0) vertex
		SpireUV.Init(FVector2D::ZeroVector, NumVerts);
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			for (const FTerrainSpire& Spire : Corridor.Spires)
			{
				for (int32 V = 0; V < NumVerts; ++V)
				{
					const FVector2D Offset(Grid.ColumnX(V % NumX, SizeX) - Spire.X, Grid.RowY(V / NumX, SizeY) - Corridor.CenterY);
					if (Offset.SizeSquared() < FMath::Square(Spire.BaseRadius * FMath::Max(Spire.YSquash, 1.f) + SpireUVMargin))
					{
						SpireUV[V] = Offset;
					}
				}
			}
		}
	}

	const TArray<FCliffRockFade> RockFades = CliffRockFades(Corridors);
	const bool bHasFeatureRock = Algo::AnyOf(Corridors, [](const FTerrainCorridor& Corridor)
	{
		return !Corridor.Spires.IsEmpty() || !Corridor.WaterGaps.IsEmpty();
	});
	for (int32 Y = 0; Y < NumY; ++Y)
	{
		// Far rows where the cliffs widened into hills: their forced rock and flat-side steepness fade out with them.
		float FarBlend = 0.f;
		for (const FTerrainCorridor& Corridor : Corridors)
		{
			FarBlend = FMath::Max(FarBlend, FTerrainHeightField::FarCliffBlend(Corridor, Grid.RowY(Y, SizeY)));
		}
		for (int32 X = 0; X < NumX; ++X)
		{
			const float PX = Grid.ColumnX(X, SizeX);
			const float PY = Grid.RowY(Y, SizeY);
			const float PZ = H(X, Y);

			// Central differences for smooth shading.
			const int32 X0 = FMath::Max(X - 1, 0), X1 = FMath::Min(X + 1, NumX - 1);
			const int32 Y0 = FMath::Max(Y - 1, 0), Y1 = FMath::Min(Y + 1, NumY - 1);
			const float DHdX = (H(X1, Y) - H(X0, Y)) / (Grid.ColumnX(X1, SizeX) - Grid.ColumnX(X0, SizeX));
			const float DHdY = (H(X, Y1) - H(X, Y0)) / (Grid.RowY(Y1, SizeY) - Grid.RowY(Y0, SizeY));
			const FVector Normal = FVector(-DHdX, -DHdY, 1.f).GetSafeNormal();

			Vertices.Add(FVector(PX, PY, PZ));
			Normals.Add(Normal);
			UV0.Add(FVector2D(PX, PY) / UVTileSize);
			// R = height above water [0..1], G = steepness [0..1]: blend sand/grass/rock in the material.
			// B = darkness [0..1], filled in by UpdateGroundDarkness below. A = 1 - path mask (1 = no path).
			float AboveWater = PZ - WaterLevel;
			const int32 V = Y * NumX + X;
			if (!Ponds.IsEmpty() && Ponds.PondIndex[V] >= 0)
			{
				// off-lane-ponds: a pond's beach is as sandy as the coast's; its bank blends back to the height above the sea.
				const FTerrainPondField::FPond& Pond = Ponds.Ponds[Ponds.PondIndex[V]];
				AboveWater = FMath::Lerp(PZ - Pond.Level, AboveWater, FMath::SmoothStep(Pond.BeachRun, Pond.BankRun, Ponds.ShoreDistance[V]));
			}
			const float HeightAlpha = MaxHeight > 0.f ? FMath::Clamp(AboveWater / MaxHeight, 0.f, 1.f) : 0.f;
			const float Path = PathCorridor ? FTerrainHeightField::PathWeight(*PathCorridor, PathHalfWidth, PX, PY) : 0.f;
			float SteepZ = Normal.Z;
			if (CliffSide[X] != 0)
			{
				const int32 Flat = X + CliffSide[X];
				const float FlatDHdX = (H(Flat, Y) - H(X, Y)) / (Grid.ColumnX(Flat, SizeX) - PX);
				SteepZ = FMath::Lerp(FVector(-FlatDHdX, -DHdY, 1.f).GetSafeNormal().Z, SteepZ, FarBlend);
			}
			float Steepness = 1.f - SteepZ;
			if (CliffZoneSteep[X] >= 0.f)
			{
				float Ramp = CliffZoneRamp[X];
				if (Ramp < 1.f)
				{
					Ramp = FMath::Clamp(Ramp + CliffRampJitter * FMath::PerlinNoise1D(PY / 1000.f + X * 0.618f), 0.f, 1.f);
				}
				Steepness = FMath::Max(Steepness, CliffZoneSteep[X] * Ramp * (1.f - FarBlend));
			}
			// #12: soft, broken rock fade around the zone; fades out with the far rows' widened face (#20).
			if (!RockFades.IsEmpty() && FarBlend < 1.f)
			{
				Steepness = FMath::Lerp(Steepness, CliffRockFadeG(RockFades, PX, PY, Steepness), 1.f - FarBlend);
			}
			if (bHasFeatureRock)
			{
				Steepness = FeatureRockG(Corridors, PX, PY, Steepness);
			}
			Colors.Add(FLinearColor(HeightAlpha, Steepness, 0.f, 1.f - Path));
			Tangents.Add(FProcMeshTangent(FVector(1.f, 0.f, DHdX).GetSafeNormal(), false));
		}
	}

	// Two triangles per cell, wound so faces point up (+Z). Each cell splits along the diagonal whose corners differ less
	// in height (HeliAce island-back-coast REQ-10: the waterline and other contours follow the ground instead of a
	// sawtooth); ties keep V1 -> V2 (FTerrainHeightField::SplitsAlongV0V3, shared with SampleGrid).
	for (int32 Y = 0; Y < NumY - 1; ++Y)
	{
		for (int32 X = 0; X < NumX - 1; ++X)
		{
			const int32 V0 = Y * NumX + X;
			const int32 V1 = V0 + 1;
			const int32 V2 = V0 + NumX;
			const int32 V3 = V2 + 1;
			if (FTerrainHeightField::SplitsAlongV0V3(Heights[V0], Heights[V1], Heights[V2], Heights[V3]))
			{
				Triangles.Append({ V0, V2, V3 });
				Triangles.Append({ V0, V3, V1 });
				continue;
			}
			Triangles.Append({ V0, V2, V1 });
			Triangles.Append({ V1, V2, V3 });
		}
	}

	GenerateTimings.MeshArraysMs += (FPlatformTime::Seconds() - ArraysStart) * 1000.0;
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TerrainGenerator_MeshSection);
		FStageTimer Timer(GenerateTimings.MeshSectionMs);
		Ground->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UV0, SpireUV, {}, {}, Colors, Tangents, /*bCreateCollision*/ true);
	}
	// Keeps the contact patches of decorations that survive a ground rebuild (construction reruns).
	if (bUpdateDarkness)
	{
		UpdateGroundDarkness();
	}
	if (GroundMaterial)
	{
		Ground->SetMaterial(0, GroundMaterial);
	}

	// Lets a dynamic navmesh rebuild over the new ground.
	FNavigationSystem::UpdateComponentData(*Ground);
}

void ATerrainGenerator::UpdateWater()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TerrainGenerator_Water);
	FStageTimer Timer(GenerateTimings.WaterMs);
	// Engine plane mesh is 100x100 cm.
	const float WaterSize = FMath::Max(SizeX, SizeY) * WaterExtent;
	Water->SetRelativeLocation(FVector(0.f, 0.f, WaterLevel));
	Water->SetRelativeScale3D(FVector(WaterSize / 100.f, WaterSize / 100.f, 1.f));
	Water->SetVisibility(bWater);

	// Shallows and shore foam: a transient instance carries the mask baked from the current heights (not saved; rebuilt
	// on construction, Generate and BeginPlay). Without ground the plain material reads as open sea.
	UMaterialInterface* Material = WaterMaterial;
	if (WaterMaterial && bWater && TerrainType != ETerrainType::WaterOnly && NumX >= 2 && NumY >= 2 && Heights.Num() == NumX * NumY)
	{
		if (UTexture2D* Mask = BakeShoreMask(Heights, GetGrid(), SizeX, SizeY, WaterLevel))
		{
			const FVector2D Size(SizeX, SizeY);
			Material = MakeWaterInstance(WaterMaterial, this, Mask, FVector2D(GetActorLocation()) - Size * 0.5, Size);
		}
	}
	if (Material)
	{
		Water->SetMaterial(0, Material);
	}

	WaterFloor->SetRelativeLocation(FVector(0.f, 0.f, WaterLevel - WaterFloorThickness * 0.5f));
	WaterFloor->SetBoxExtent(FVector(WaterSize * 0.5f, WaterSize * 0.5f, WaterFloorThickness * 0.5f));
	WaterFloor->SetCollisionEnabled(bWater ? ECollisionEnabled::QueryAndPhysics : ECollisionEnabled::NoCollision);

	UpdatePonds();
}

void ATerrainGenerator::UpdatePonds()
{
	for (UProceduralMeshComponent* Surface : PondSurfaces)
	{
		if (IsValid(Surface))
		{
			Surface->DestroyComponent();
		}
	}
	PondSurfaces.Reset();
	if (!bWater || Ponds.IsEmpty() || Ponds.PondIndex.Num() != NumX * NumY)
	{
		return;
	}

	const FTerrainGrid& Grid = GetGrid();
	const float WaterSize = FMath::Max(SizeX, SizeY) * WaterExtent;
	for (int32 Index = 0; Index < Ponds.Ponds.Num(); ++Index)
	{
		const FTerrainPondField::FPond& Pond = Ponds.Ponds[Index];
		// The ground's own cells, so the two meet on the waterline.
		TArray<FVector> Vertices;
		TArray<FVector> Normals;
		TArray<FVector2D> UV0;
		TArray<FProcMeshTangent> Tangents;
		TArray<int32> Triangles;
		TMap<int32, int32> VertexOf;
		auto Vertex = [&](int32 X, int32 Y)
		{
			if (const int32* Found = VertexOf.Find(Y * NumX + X))
			{
				return *Found;
			}
			const FVector P(Grid.ColumnX(X, SizeX), Grid.RowY(Y, SizeY), Pond.Level);
			Normals.Add(FVector::UpVector);
			// Same mapping as the sea plane's 0..1 over WaterSize.
			UV0.Add(FVector2D(P) / WaterSize + FVector2D(0.5, 0.5));
			Tangents.Add(FProcMeshTangent(1.f, 0.f, 0.f));
			return VertexOf.Add(Y * NumX + X, Vertices.Add(P));
		};
		for (int32 Y = Pond.Min.Y; Y < Pond.Max.Y; ++Y)
		{
			for (int32 X = Pond.Min.X; X < Pond.Max.X; ++X)
			{
				if (Ponds.PondOfCell(Grid, X, Y) == Index)
				{
					const int32 V0 = Vertex(X, Y);
					const int32 V1 = Vertex(X + 1, Y);
					const int32 V2 = Vertex(X, Y + 1);
					const int32 V3 = Vertex(X + 1, Y + 1);
					Triangles.Append({ V0, V2, V1, V1, V2, V3 });
				}
			}
		}

		UProceduralMeshComponent* Surface = NewObject<UProceduralMeshComponent>(this,
			MakeUniqueObjectName(this, UProceduralMeshComponent::StaticClass(), TEXT("PondSurface")), RF_Transient);
		Surface->bUseAsyncCooking = bAsyncCollisionCooking;
		Surface->SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
		Surface->SetGenerateOverlapEvents(false);
		Surface->SetCanEverAffectNavigation(false);
		Surface->SetCastShadow(false);
		Surface->ComponentTags.Add(TEXT("Water"));
		Surface->SetupAttachment(Ground);
		Surface->RegisterComponent();
		Surface->CreateMeshSection_LinearColor(0, Vertices, Triangles, Normals, UV0, TArray<FLinearColor>(), Tangents, /*bCreateCollision*/ true);

		if (WaterMaterial)
		{
			const FVector2D Min(Grid.ColumnX(Pond.Min.X, SizeX), Grid.RowY(Pond.Min.Y, SizeY));
			const FVector2D Size = FVector2D(Grid.ColumnX(Pond.Max.X, SizeX), Grid.RowY(Pond.Max.Y, SizeY)) - Min;
			UTexture2D* Mask = BakePondMask(Ponds, Index, Grid, SizeX, SizeY, Min, Size);
			Surface->SetMaterial(0, Mask ? MakeWaterInstance(WaterMaterial, Surface, Mask, FVector2D(GetActorLocation()) + Min, Size) : WaterMaterial.Get());
		}
		PondSurfaces.Add(Surface);
	}
}

void ATerrainGenerator::ClearDecorations()
{
	for (TArray<TObjectPtr<UHierarchicalInstancedStaticMeshComponent>>* Components : { &DecorationComponents })
	{
		for (UHierarchicalInstancedStaticMeshComponent* Component : *Components)
		{
			if (IsValid(Component))
			{
				RemoveInstanceComponent(Component);
				Component->DestroyComponent();
			}
		}
		Components->Reset();
	}
}

void ATerrainGenerator::UpdateGroundDarkness()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(TerrainGenerator_GroundDarkness);
	FStageTimer Timer(GenerateTimings.GroundDarknessMs);
	FProcMeshSection* Section = Ground->GetProcMeshSection(0);
	if (Section == nullptr || NumX < 2 || NumY < 2 || Heights.Num() != NumX * NumY || Section->ProcVertexBuffer.Num() != Heights.Num())
	{
		return;
	}

	const FTerrainGrid Grid = GetGrid();
	TArray<float> Darkness;
	FTerrainHeightField::ComputeOcclusion(Heights, Grid, SizeX, SizeY, OcclusionRadius, OcclusionDepth, Darkness);
	if (ContactDarkening > 0.f)
	{
		for (const UHierarchicalInstancedStaticMeshComponent* Component : DecorationComponents)
		{
			const UStaticMesh* Mesh = IsValid(Component) ? Component->GetStaticMesh() : nullptr;
			if (Mesh == nullptr)
			{
				continue;
			}
			// Centred on the bounds centre, where the scatter put the sample. Unusable bounds get a 1 m reach.
			const FBox Box = Mesh->GetBounds().GetBox();
			const bool bUsable = Box.IsValid && !Box.ContainsNaN() && Box.GetExtent().GetMax() < 1.0e6 && !Box.GetExtent().IsNearlyZero();
			const FVector CenterXY = bUsable ? FVector(Box.GetCenter().X, Box.GetCenter().Y, 0.f) : FVector::ZeroVector;
			const float Reach = bUsable ? FVector2D(Box.GetExtent()).Size() : 100.f;
			for (int32 Instance = 0; Instance < Component->GetInstanceCount(); ++Instance)
			{
				FTransform Transform;
				Component->GetInstanceTransform(Instance, Transform, /*bWorldSpace*/ false);
				FTerrainHeightField::AddContactDarkening(Grid, SizeX, SizeY, FVector2D(Transform.TransformPosition(CenterXY)),
					Reach * Transform.GetScale3D().X * ContactRadiusScale, ContactDarkening, Darkness);
			}
		}
	}

	// Only B changes: positions, normals and collision stay as built.
	for (int32 Index = 0; Index < Darkness.Num(); ++Index)
	{
		Section->ProcVertexBuffer[Index].Color.B = (uint8)FMath::RoundToInt(FMath::Clamp(Darkness[Index], 0.f, 1.f) * 255.f);
	}
	Ground->MarkRenderStateDirty();
}

void ATerrainGenerator::GenerateDecorations()
{
	ClearDecorations();
	if (TerrainType == ETerrainType::WaterOnly || NumX < 2 || NumY < 2 || Heights.Num() != NumX * NumY)
	{
		return;
	}

	if (DecorationSet == nullptr)
	{
		// The old decorations are gone, and so are their contact patches.
		UpdateGroundDarkness();
		return;
	}

	const TArray<FTerrainDecorationEntry>& Entries = DecorationSet->Entries;
	TArray<FTerrainDecorationMeshInfo> MeshInfo;
	MeshInfo.SetNum(Entries.Num());
	for (int32 Index = 0; Index < Entries.Num(); ++Index)
	{
		if (const UStaticMesh* Mesh = Entries[Index].Mesh)
		{
			const FBox Box = Mesh->GetBounds().GetBox();
			// Some imports report empty or garbage bounds (non-finite, kilometres wide): treat them as a point and say so.
			constexpr double MaxSaneExtent = 1.0e6;
			if (!Box.IsValid || Box.ContainsNaN() || Box.GetExtent().GetMax() > MaxSaneExtent || Box.GetExtent().IsNearlyZero())
			{
				UE_LOG(LogTemp, Warning, TEXT("TerrainGenerator %s: decoration mesh %s has unusable bounds (%s); placed as a point."),
					*GetName(), *Mesh->GetName(), *Box.ToString());
				continue;
			}
			// Measured from the bounds centre, which the scatter puts on the sample (see FTerrainDecorationMeshInfo).
			MeshInfo[Index].CenterXY = FVector2D(Box.GetCenter());
			MeshInfo[Index].RadiusXY = FVector2D(Box.GetExtent()).Size();
			MeshInfo[Index].Height = FMath::Max(0.f, Box.Max.Z);
		}
	}

	FTerrainCorridor Lane;
	if (Corridors.IsValidIndex(DecorationCorridorIndex))
	{
		Lane = Corridors[DecorationCorridorIndex];
	}
	else
	{
		Lane.CenterY = 0.f;
		Lane.StartX = -SizeX * 0.5f;
		Lane.EndX = SizeX * 0.5f;
	}

	FTerrainDecorationGround GroundQuery;
	GroundQuery.HeightAboveWater = [this](const FVector2D& P) { return LocalHeightAboveWater(P); };
	GroundQuery.Normal = [this](const FVector2D& P) { return LocalNormal(P); };
	const bool bPonds = bWater && !Ponds.IsEmpty();
	if (bPonds || DecorationBlocked)
	{
		GroundQuery.Blocked = [this, bPonds, Origin = FVector2D(GetActorLocation())](const FVector2D& P, float Radius)
		{
			return (bPonds && Ponds.Touches(GetGrid(), SizeX, SizeY, P, Radius, PondWetShore)) || (DecorationBlocked && DecorationBlocked(Origin + P, Radius));
		};
	}
	GroundQuery.WaterZ = WaterLevel;
	GroundQuery.bHasWater = bWater;

	FRandomStream Stream(HashCombine(GetTypeHash(Seed), GetTypeHash(DecorationSeedSalt)));
	TArray<TArray<FTransform>> PerEntry;
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(TerrainGenerator_Scatter);
		FStageTimer Timer(GenerateTimings.ScatterMs);
		FTerrainDecorationScatter::Scatter(*DecorationSet, MeshInfo, Lane, GroundQuery, Stream, PerEntry);
	}
	const double InstancesStart = FPlatformTime::Seconds();

	auto MakeComponent = [this](UStaticMesh* Mesh, const TCHAR* Prefix)
	{
		const FName Name = MakeUniqueObjectName(this, UHierarchicalInstancedStaticMeshComponent::StaticClass(),
			*FString::Printf(TEXT("%s_%s"), Prefix, *Mesh->GetName()));
		UHierarchicalInstancedStaticMeshComponent* Component = NewObject<UHierarchicalInstancedStaticMeshComponent>(this, Name, RF_Transactional);
		Component->CreationMethod = EComponentCreationMethod::Instance;
		Component->SetStaticMesh(Mesh);
		Component->SetGenerateOverlapEvents(false);
		Component->SetCanEverAffectNavigation(false);
		Component->SetupAttachment(Ground);
		return Component;
	};
	// Visible and purely visual (REQ-16 in HeliAce): nothing hits, blocks or navigates on decorations.
	auto MakeVisual = [&](int32 Index, const TCHAR* Prefix)
	{
		UStaticMesh* Mesh = Entries[Index].Mesh;
		UHierarchicalInstancedStaticMeshComponent* Component = MakeComponent(Mesh, Prefix);
		if (UMaterialInterface* Material = Entries[Index].Material)
		{
			for (int32 Slot = 0; Slot < Mesh->GetStaticMaterials().Num(); ++Slot)
			{
				Component->SetMaterial(Slot, Material);
			}
		}
		Component->SetCollisionProfileName(UCollisionProfile::NoCollision_ProfileName);
		Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component->SetCastShadow(Entries[Index].bCastShadow);
		Component->SetCullDistances(0, FMath::RoundToInt(Entries[Index].CullDistance));
		Component->RegisterComponent();
		AddInstanceComponent(Component);
		DecorationComponents.Add(Component);
		return Component;
	};

	// One HISM per mesh and material override, shared by entries that use the same pair.
	TMap<TPair<UStaticMesh*, UMaterialInterface*>, UHierarchicalInstancedStaticMeshComponent*> ByMesh;
	for (int32 Index = 0; Index < Entries.Num(); ++Index)
	{
		if (Entries[Index].Mesh == nullptr || PerEntry[Index].IsEmpty())
		{
			continue;
		}
		UHierarchicalInstancedStaticMeshComponent*& Component = ByMesh.FindOrAdd(MakeTuple(Entries[Index].Mesh.Get(), Entries[Index].Material.Get()));
		if (Component == nullptr)
		{
			Component = MakeVisual(Index, TEXT("Decor"));
		}
		Component->AddInstances(PerEntry[Index], /*bShouldReturnIndices*/ false, /*bWorldSpace*/ false);
	}

	GenerateTimings.InstancesMs += (FPlatformTime::Seconds() - InstancesStart) * 1000.0;

	UpdateGroundDarkness();
}

float ATerrainGenerator::LocalHeightAboveWater(const FVector2D& LocalXY) const
{
	return FTerrainHeightField::SampleGrid(Heights, GetGrid(), SizeX, SizeY, LocalXY.X, LocalXY.Y) - WaterLevel;
}

FVector ATerrainGenerator::LocalNormal(const FVector2D& LocalXY) const
{
	const float DX = FMath::Max(StepX, 1.f) * 0.5f;
	const float DY = FMath::Max(StepY, 1.f) * 0.5f;
	const float DHdX = (LocalHeightAboveWater(LocalXY + FVector2D(DX, 0.f)) - LocalHeightAboveWater(LocalXY - FVector2D(DX, 0.f))) / (2.f * DX);
	const float DHdY = (LocalHeightAboveWater(LocalXY + FVector2D(0.f, DY)) - LocalHeightAboveWater(LocalXY - FVector2D(0.f, DY))) / (2.f * DY);
	return FVector(-DHdX, -DHdY, 1.f).GetSafeNormal();
}

float ATerrainGenerator::GetWaterZ() const
{
	return GetActorLocation().Z + WaterLevel;
}

float ATerrainGenerator::GetHeightAt(FVector2D WorldXY) const
{
	const FVector Origin = GetActorLocation();
	if (TerrainType == ETerrainType::WaterOnly || NumX < 2 || NumY < 2 || Heights.Num() != NumX * NumY)
	{
		return Origin.Z + WaterLevel;
	}

	return Origin.Z + FTerrainHeightField::SampleGrid(Heights, GetGrid(), SizeX, SizeY, WorldXY.X - Origin.X, WorldXY.Y - Origin.Y);
}

float ATerrainGenerator::GetSurfaceHeightAt(FVector2D WorldXY) const
{
	const float GroundZ = GetHeightAt(WorldXY);
	const FVector Origin = GetActorLocation();
	const FTerrainPondField::FPond* Pond = PondAt(WorldXY - FVector2D(Origin));
	return bWater ? FMath::Max(GroundZ, Pond ? float(Origin.Z) + Pond->Level : GetWaterZ()) : GroundZ;
}

const FTerrainPondField::FPond* ATerrainGenerator::PondAt(const FVector2D& LocalXY) const
{
	if (!bWater || Ponds.IsEmpty() || Ponds.PondIndex.Num() != NumX * NumY
		|| FMath::Abs(LocalXY.X) > SizeX * 0.5f || FMath::Abs(LocalXY.Y) > SizeY * 0.5f)
	{
		return nullptr;
	}
	const FTerrainGrid& Grid = GetGrid();
	const int32 X = FMath::Min(FMath::FloorToInt(Grid.ColumnAt(LocalXY.X, SizeX)), NumX - 2);
	const int32 Y = FMath::Min(FMath::FloorToInt(Grid.RowAt(LocalXY.Y, SizeY)), NumY - 2);
	const int32 Index = Ponds.PondOfCell(Grid, X, Y);
	return Index != INDEX_NONE ? &Ponds.Ponds[Index] : nullptr;
}

bool ATerrainGenerator::IsNearPond(FVector2D WorldXY, float Radius) const
{
	return bWater && Ponds.PondIndex.Num() == NumX * NumY
		&& Ponds.Touches(GetGrid(), SizeX, SizeY, WorldXY - FVector2D(GetActorLocation()), Radius, PondWetShore);
}

bool ATerrainGenerator::IsLand(FVector2D WorldXY, float MinHeightAboveWater) const
{
	if (TerrainType == ETerrainType::WaterOnly)
	{
		return false;
	}
	const FVector Origin = GetActorLocation();
	const float GroundZ = GetHeightAt(WorldXY);
	const FTerrainPondField::FPond* Pond = PondAt(WorldXY - FVector2D(Origin));
	return GroundZ - GetWaterZ() >= MinHeightAboveWater && (Pond == nullptr || GroundZ > Origin.Z + Pond->Level);
}

