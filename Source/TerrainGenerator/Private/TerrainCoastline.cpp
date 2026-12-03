// Copyright 2026 [HeliAce: Denis Kruchok, Denis Romanovsky]. All rights reserved.

#include "TerrainCoastline.h"

#include "Math/RandomStream.h"
#include "TerrainIslandEnds.h"

namespace TerrainIslandEnds
{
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
		// Peninsulas point mostly straight out, so they stay inside the mesh; the bay may sit further round.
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
}

using namespace TerrainIslandEnds;

namespace
{
	/**
	 * How far the coastline noise moves the outline along its normals at CoastlineNoise 1, cm (either way). Today's
	 * per-point ShoreT scaling moved the waterline a few metres within the shore; this keeps that size of wobble.
	 */
	constexpr float CoastNoiseAmplitude = 600.f;
	/** Around the lane's back crossing the noise fades out, so the land still starts exactly at StartX on the lane. */
	constexpr float BackCrossingQuiet = 1500.f;
	constexpr float BackCrossingFade = 3000.f;

	/** A dense, uneven outline before resampling. */
	struct FRawOutline
	{
		TArray<FVector2D> Points;
		TArray<float> Back;
		TArray<float> Front;

		void Add(const FVector2D& P, float InBack, float InFront)
		{
			if (Points.Num() > 0 && FVector2D::DistSquared(Points.Last(), P) < 1.f)
			{
				return;
			}
			Points.Add(P);
			Back.Add(InBack);
			Front.Add(InFront);
		}
	};

	void ComputeNormals(const TArray<FVector2D>& Points, TArray<FVector2D>& OutNormals)
	{
		const int32 N = Points.Num();
		OutNormals.SetNumUninitialized(N);
		for (int32 I = 0; I < N; ++I)
		{
			const FVector2D Tangent = Points[(I + 1) % N] - Points[(I + N - 1) % N];
			// Counter-clockwise: land on the left, so outward is the tangent turned right.
			OutNormals[I] = FVector2D(Tangent.Y, -Tangent.X).GetSafeNormal();
		}
	}

	/**
	 * 1D squared distance transform (Felzenszwalb-Huttenlocher) of F over N samples one unit apart: OutD[q] =
	 * min_p (q - p)^2 + F[p], OutArg[q] = that p. Scratch arrays V (N) and Z (N + 1).
	 */
	void DistanceTransform1D(const double* F, int32 N, double* OutD, int32* OutArg, int32* V, double* Z)
	{
		int32 K = 0;
		V[0] = 0;
		Z[0] = -TNumericLimits<double>::Max();
		Z[1] = TNumericLimits<double>::Max();
		for (int32 Q = 1; Q < N; ++Q)
		{
			double S = 0.0;
			while (true)
			{
				const int32 P = V[K];
				S = ((F[Q] + double(Q) * Q) - (F[P] + double(P) * P)) / (2.0 * (Q - P));
				if (S <= Z[K] && K > 0)
				{
					--K;
					continue;
				}
				break;
			}
			if (S <= Z[K])
			{
				// K == 0 and the new parabola wins everywhere.
				V[0] = Q;
				Z[0] = -TNumericLimits<double>::Max();
				Z[1] = TNumericLimits<double>::Max();
				continue;
			}
			++K;
			V[K] = Q;
			Z[K] = S;
			Z[K + 1] = TNumericLimits<double>::Max();
		}
		K = 0;
		for (int32 Q = 0; Q < N; ++Q)
		{
			while (Z[K + 1] < Q)
			{
				++K;
			}
			const int32 P = V[K];
			OutD[Q] = double(Q - P) * (Q - P) + F[P];
			OutArg[Q] = P;
		}
	}
}

float FIslandCoastline::StartCapEndX(const FTerrainCorridor& Corridor, int32 Seed)
{
	// Far enough ahead of StartX that the rounded outline (bumps included) meets the centre line at StartX.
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

FIslandCoastline FIslandCoastline::Build(const FTerrainHeightParams& Params, const FTerrainCorridor& Corridor, float Spacing)
{
	FIslandCoastline Coast;
	if (!Corridor.bDefineLandWidth || Params.Type != ETerrainType::Island || Spacing <= 0.f)
	{
		return Coast;
	}
	const float StartX = FMath::Min(Corridor.StartX, Corridor.EndX);
	const float EndX = FMath::Max(Corridor.StartX, Corridor.EndX);
	const float HalfLand = FMath::Max((Corridor.LandPlusY + Corridor.LandMinusY) * 0.5f, 1.f);
	const float MidY = Corridor.CenterY + (Corridor.LandPlusY - Corridor.LandMinusY) * 0.5f;
	const float Base = StartCapEndX(Corridor, Params.Seed);
	const FEndBumps EndBumps = MakeEndBumps(Params.Seed);
	const FEndBumps StartBumps = MakeStartBumps(Params.Seed);

	// Dense outline, counter-clockwise: the -Y side forward, the front cap, the +Y side back, the start cap.
	FRawOutline Raw;
	const float SideLength = FMath::Max(EndX - Base, 0.f);
	const int32 SideSteps = FMath::Max(1, FMath::CeilToInt(SideLength / 50.f));
	for (int32 I = 0; I < SideSteps; ++I)
	{
		Raw.Add(FVector2D(Base + SideLength * I / SideSteps, MidY - HalfLand), 0.f, 0.f);
	}
	auto AddCap = [&](bool bFront)
	{
		const TConstArrayView<FEndBump> Bumps = bFront ? TConstArrayView<FEndBump>(EndBumps) : TConstArrayView<FEndBump>(StartBumps);
		const float Length = HalfLand * (bFront ? EndCapShare : StartCapShare);
		const int32 Steps = FMath::Max(512, FMath::CeilToInt(PI * (HalfLand + Length) / 20.f));
		for (int32 I = 0; I < Steps; ++I)
		{
			// Front: Psi -pi/2 -> pi/2 (Y rising); start: pi/2 -> -pi/2 (Y falling), both counter-clockwise.
			const float T = float(I) / Steps;
			const float Psi = bFront ? FMath::Lerp(-HALF_PI, HALF_PI, T) : FMath::Lerp(HALF_PI, -HALF_PI, T);
			const float Radius = EndRadius(Bumps, Psi);
			const float Out = Length * Radius * FMath::Cos(Psi);
			const FVector2D P(bFront ? EndX + Out : Base - Out, MidY + HalfLand * Radius * FMath::Sin(Psi));
			// Eases in along the cap's arc with zero slope where it meets the sides.
			const float Share = FMath::SmoothStep(0.f, 1.f, FMath::Max(FMath::Cos(Psi), 0.f));
			Raw.Add(P, bFront ? 0.f : Share, bFront ? Share : 0.f);
		}
	};
	AddCap(true);
	for (int32 I = 0; I < SideSteps; ++I)
	{
		Raw.Add(FVector2D(EndX - SideLength * I / SideSteps, MidY + HalfLand), 0.f, 0.f);
	}
	AddCap(false);

	// Resample to even spacing.
	const int32 RawNum = Raw.Points.Num();
	TArray<double> Cumulative;
	Cumulative.SetNumUninitialized(RawNum + 1);
	Cumulative[0] = 0.0;
	for (int32 I = 0; I < RawNum; ++I)
	{
		Cumulative[I + 1] = Cumulative[I] + FVector2D::Distance(Raw.Points[I], Raw.Points[(I + 1) % RawNum]);
	}
	const double Perimeter = Cumulative[RawNum];
	const int32 Count = FMath::Max(3, FMath::RoundToInt(Perimeter / Spacing));
	const double Step = Perimeter / Count;
	Coast.Points.SetNumUninitialized(Count);
	Coast.BackShares.SetNumUninitialized(Count);
	Coast.FrontShares.SetNumUninitialized(Count);
	int32 Segment = 0;
	for (int32 I = 0; I < Count; ++I)
	{
		const double S = I * Step;
		while (Segment < RawNum - 1 && Cumulative[Segment + 1] <= S)
		{
			++Segment;
		}
		const int32 Next = (Segment + 1) % RawNum;
		const double Length = Cumulative[Segment + 1] - Cumulative[Segment];
		const float Alpha = Length > 0.0 ? float((S - Cumulative[Segment]) / Length) : 0.f;
		Coast.Points[I] = FMath::Lerp(Raw.Points[Segment], Raw.Points[Next], Alpha);
		Coast.BackShares[I] = FMath::Lerp(Raw.Back[Segment], Raw.Back[Next], Alpha);
		Coast.FrontShares[I] = FMath::Lerp(Raw.Front[Segment], Raw.Front[Next], Alpha);
	}
	ComputeNormals(Coast.Points, Coast.Normals);

	// Coastline noise along the normals, anchored in world space like the ground's noise, quiet around the lane's back
	// crossing (StartX on the centre line) so the land still starts there (island-back-coast REQ-1).
	const float Amplitude = CoastNoiseAmplitude * Params.CoastlineNoise;
	if (Amplitude > 0.f)
	{
		const FVector2D NoiseOffset = FTerrainHeightField::MakeNoiseOffset(Params.Seed);
		const FVector2D Crossing(StartX, Corridor.CenterY);
		int32 CrossingIndex = 0;
		for (int32 I = 1; I < Count; ++I)
		{
			if (FVector2D::DistSquared(Coast.Points[I], Crossing) < FVector2D::DistSquared(Coast.Points[CrossingIndex], Crossing))
			{
				CrossingIndex = I;
			}
		}
		const float Quiet = Corridor.HalfWidth + BackCrossingQuiet;
		for (int32 I = 0; I < Count; ++I)
		{
			const int32 Apart = FMath::Abs(I - CrossingIndex);
			const float Along = float(FMath::Min(Apart, Count - Apart) * Step);
			const float Weight = FMath::SmoothStep(0.f, 1.f, (Along - Quiet) / BackCrossingFade);
			const FVector2D& P = Coast.Points[I];
			const float Noise = FMath::PerlinNoise2D(FVector2D(P.X + Params.NoiseOriginX, P.Y + Params.NoiseOriginY) * (Params.NoiseScale * 3.f)
				- NoiseOffset);
			Coast.Points[I] += Coast.Normals[I] * (Amplitude * Weight * Noise);
		}
		ComputeNormals(Coast.Points, Coast.Normals);
	}
	return Coast;
}

FVector2D FIslandCoastline::CrossingsAtY(float Y) const
{
	float MinX = TNumericLimits<float>::Max();
	float MaxX = TNumericLimits<float>::Lowest();
	const int32 N = Points.Num();
	for (int32 I = 0; I < N; ++I)
	{
		const FVector2D& A = Points[I];
		const FVector2D& B = Points[(I + 1) % N];
		if ((A.Y > Y) != (B.Y > Y))
		{
			const float X = float(A.X + (Y - A.Y) / (B.Y - A.Y) * (B.X - A.X));
			MinX = FMath::Min(MinX, X);
			MaxX = FMath::Max(MaxX, X);
		}
	}
	return MinX <= MaxX ? FVector2D(MinX, MaxX) : FVector2D::ZeroVector;
}

bool FIslandCoastline::Contains(const FVector2D& P) const
{
	bool bInside = false;
	const int32 N = Points.Num();
	for (int32 I = 0; I < N; ++I)
	{
		const FVector2D& A = Points[I];
		const FVector2D& B = Points[(I + 1) % N];
		if ((A.Y > P.Y) != (B.Y > P.Y) && P.X < A.X + (P.Y - A.Y) / (B.Y - A.Y) * (B.X - A.X))
		{
			bInside = !bInside;
		}
	}
	return bInside;
}

float FIslandCoastline::SegmentDistanceSquared(int32 Index, const FVector2D& P, float& OutAlong, float& OutSide) const
{
	const FVector2D& A = Points[Index];
	const FVector2D& B = Points[(Index + 1) % Points.Num()];
	const FVector2D AB = B - A;
	const double LengthSquared = AB.SizeSquared();
	OutAlong = LengthSquared > 0.0 ? float(FMath::Clamp(FVector2D::DotProduct(P - A, AB) / LengthSquared, 0.0, 1.0)) : 0.f;
	const FVector2D Closest = A + AB * OutAlong;
	OutSide = float(FVector2D::DotProduct(P - A, FVector2D(AB.Y, -AB.X)));
	return float(FVector2D::DistSquared(P, Closest));
}

float FIslandCoastline::SignedDistanceNear(const FVector2D& P, int32 Around, int32 Radius, float* OutBackShare, float* OutFrontShare,
	int32* OutSegment) const
{
	const int32 N = Points.Num();
	if (N < 3)
	{
		return 0.f;
	}
	Radius = FMath::Min(Radius, N / 2);
	float Best = TNumericLimits<float>::Max();
	int32 BestIndex = 0;
	float BestAlong = 0.f;
	float BestSide = 0.f;
	for (int32 K = -Radius; K <= Radius; ++K)
	{
		const int32 Index = ((Around + K) % N + N) % N;
		float Along = 0.f;
		float Side = 0.f;
		const float DistanceSquared = SegmentDistanceSquared(Index, P, Along, Side);
		if (DistanceSquared < Best)
		{
			Best = DistanceSquared;
			BestIndex = Index;
			BestAlong = Along;
			BestSide = Side;
		}
	}
	const int32 Next = (BestIndex + 1) % N;
	// At a vertex the segment's own side can be wrong on a bend; the vertex normal is right.
	if (BestAlong <= 0.f)
	{
		BestSide = float(FVector2D::DotProduct(P - Points[BestIndex], Normals[BestIndex]));
	}
	else if (BestAlong >= 1.f)
	{
		BestSide = float(FVector2D::DotProduct(P - Points[Next], Normals[Next]));
	}
	if (OutBackShare != nullptr)
	{
		*OutBackShare = FMath::Lerp(BackShares[BestIndex], BackShares[Next], BestAlong);
	}
	if (OutFrontShare != nullptr)
	{
		*OutFrontShare = FMath::Lerp(FrontShares[BestIndex], FrontShares[Next], BestAlong);
	}
	if (OutSegment != nullptr)
	{
		*OutSegment = BestIndex;
	}
	const float Distance = FMath::Sqrt(Best);
	return BestSide > 0.f ? -Distance : Distance;
}

float FIslandCoastline::SignedDistanceBrute(const FVector2D& P, float* OutBackShare, float* OutFrontShare) const
{
	const int32 N = Points.Num();
	int32 Nearest = 0;
	float Best = TNumericLimits<float>::Max();
	for (int32 I = 0; I < N; ++I)
	{
		float Along = 0.f;
		float Side = 0.f;
		const float DistanceSquared = SegmentDistanceSquared(I, P, Along, Side);
		if (DistanceSquared < Best)
		{
			Best = DistanceSquared;
			Nearest = I;
		}
	}
	const float Distance = FMath::Abs(SignedDistanceNear(P, Nearest, 1, OutBackShare, OutFrontShare));
	return Contains(P) ? Distance : -Distance;
}

void FCoastDistanceField::Build(const FIslandCoastline& Coast, const FBox2D& Bounds, float InCell)
{
	Cell = FMath::Max(InCell, 1.f);
	NumX = NumY = 0;
	Feature.Reset();
	const int32 N = Coast.Num();
	if (N < 3)
	{
		return;
	}
	// The raster covers the coast too: a coast past the mesh edge (the island's far side can reach it) still seeds every
	// vertex, so distances near the edge stay exact.
	FBox2D Covered = Bounds;
	for (const FVector2D& P : Coast.Points)
	{
		Covered += P;
	}
	Covered = Covered.ExpandBy(2.f * Cell);
	Origin = Covered.Min;
	const FVector2D Size = Covered.Max - Covered.Min;
	NumX = FMath::Max(2, FMath::CeilToInt(Size.X / Cell) + 1);
	NumY = FMath::Max(2, FMath::CeilToInt(Size.Y / Cell) + 1);
	const int32 Total = NumX * NumY;

	// Seeds: each coast vertex at its nearest node (the closest vertex wins a node).
	constexpr double Far = 1e20;
	TArray<double> F;
	F.Init(Far, Total);
	TArray<int32> Seed;
	Seed.Init(INDEX_NONE, Total);
	TArray<float> SeedGap;
	SeedGap.Init(TNumericLimits<float>::Max(), Total);
	for (int32 I = 0; I < N; ++I)
	{
		const FVector2D Local = (Coast.Points[I] - Origin) / Cell;
		const int32 Col = FMath::Clamp(FMath::RoundToInt(Local.X), 0, NumX - 1);
		const int32 Row = FMath::Clamp(FMath::RoundToInt(Local.Y), 0, NumY - 1);
		const int32 Node = Row * NumX + Col;
		const float Gap = float(FVector2D::DistSquared(Local, FVector2D(Col, Row)));
		if (Gap < SeedGap[Node])
		{
			SeedGap[Node] = Gap;
			Seed[Node] = I;
			F[Node] = 0.0;
		}
	}

	// Exact squared distance transform with the nearest seed: rows, then columns.
	const int32 Longest = FMath::Max(NumX, NumY);
	TArray<double> Line, LineD, Z;
	TArray<int32> LineArg, V;
	Line.SetNumUninitialized(Longest);
	LineD.SetNumUninitialized(Longest);
	Z.SetNumUninitialized(Longest + 1);
	LineArg.SetNumUninitialized(Longest);
	V.SetNumUninitialized(Longest);
	TArray<double> RowD;
	RowD.SetNumUninitialized(Total);
	TArray<int32> RowSeed;
	RowSeed.SetNumUninitialized(Total);
	for (int32 Row = 0; Row < NumY; ++Row)
	{
		DistanceTransform1D(F.GetData() + Row * NumX, NumX, LineD.GetData(), LineArg.GetData(), V.GetData(), Z.GetData());
		for (int32 Col = 0; Col < NumX; ++Col)
		{
			RowD[Row * NumX + Col] = LineD[Col];
			RowSeed[Row * NumX + Col] = Seed[Row * NumX + LineArg[Col]];
		}
	}
	Feature.SetNumUninitialized(Total);
	for (int32 Col = 0; Col < NumX; ++Col)
	{
		for (int32 Row = 0; Row < NumY; ++Row)
		{
			Line[Row] = RowD[Row * NumX + Col];
		}
		DistanceTransform1D(Line.GetData(), NumY, LineD.GetData(), LineArg.GetData(), V.GetData(), Z.GetData());
		for (int32 Row = 0; Row < NumY; ++Row)
		{
			Feature[Row * NumX + Col] = FMath::Max(RowSeed[LineArg[Row] * NumX + Col], 0);
		}
	}
}

float FCoastDistanceField::Sample(const FIslandCoastline& Coast, const FVector2D& P, float* OutBackShare, float* OutFrontShare) const
{
	const int32 N = Coast.Num();
	if (!IsValid() || N < 3)
	{
		return 0.f;
	}
	const FVector2D Local = (P - Origin) / Cell;
	const int32 X0 = FMath::Clamp(FMath::FloorToInt(Local.X), 0, NumX - 2);
	const int32 Y0 = FMath::Clamp(FMath::FloorToInt(Local.Y), 0, NumY - 2);
	const int32 Base = Y0 * NumX + X0;
	const int32 Corners[4] = { Feature[Base], Feature[Base + 1], Feature[Base + NumX], Feature[Base + NumX + 1] };

	// Usually all four nearest vertices lie close together on the coast and one search covers them; near a ridge (two
	// coasts equally far) each side gets its own.
	int32 Searched[4];
	int32 NumSearched = 0;
	float Best = 0.f;
	float BestAbs = TNumericLimits<float>::Max();
	float BestBack = 0.f;
	float BestFront = 0.f;
	for (const int32 Corner : Corners)
	{
		bool bCovered = false;
		for (int32 I = 0; I < NumSearched && !bCovered; ++I)
		{
			const int32 Apart = FMath::Abs(Corner - Searched[I]);
			bCovered = FMath::Min(Apart, N - Apart) <= SearchRadius / 2;
		}
		if (bCovered)
		{
			continue;
		}
		Searched[NumSearched++] = Corner;
		float Back = 0.f;
		float Front = 0.f;
		const float Distance = Coast.SignedDistanceNear(P, Corner, SearchRadius, &Back, &Front);
		if (FMath::Abs(Distance) < BestAbs)
		{
			BestAbs = FMath::Abs(Distance);
			Best = Distance;
			BestBack = Back;
			BestFront = Front;
		}
	}
	if (OutBackShare != nullptr)
	{
		*OutBackShare = BestBack;
	}
	if (OutFrontShare != nullptr)
	{
		*OutFrontShare = BestFront;
	}
	return Best;
}
