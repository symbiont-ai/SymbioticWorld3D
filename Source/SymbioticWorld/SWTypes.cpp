#include "SWTypes.h"

namespace
{
	// Box–Muller from the seeded stream, so runs stay reproducible.
	float GaussianFromStream(FRandomStream& Rng)
	{
		float U1 = Rng.FRand();
		float U2 = Rng.FRand();
		U1 = FMath::Max(U1, 1e-7f);
		return FMath::Sqrt(-2.f * FMath::Loge(U1)) * FMath::Cos(2.f * PI * U2);
	}
}

FSWGenome FSWGenome::Mutated(FRandomStream& Rng, float Sigma) const
{
	FSWGenome Child = *this;
	Child.Alpha   += Sigma * GaussianFromStream(Rng);
	Child.Epsilon += Sigma * GaussianFromStream(Rng);
	Child.Social  += Sigma * GaussianFromStream(Rng);
	Child.EnvEffect += Sigma * GaussianFromStream(Rng);
	Child.Clamp();
	return Child;
}

void FSWGenome::MutateExtras(FRandomStream& Rng, ESWInheritanceMode Mode, float LambdaSigma, float PriorSigma, int32 NumBlocks, int32 NumActions)
{
	// Called only when an inheritance arm is on (see ASWWorldManager::MakeChildGenome), so a run with
	// InheritanceMode None never reaches these draws and its stream is exactly what it always was.
	if (Mode == ESWInheritanceMode::Lamarckian)
	{
		Lambda += LambdaSigma * GaussianFromStream(Rng);
	}
	else if (Mode == ESWInheritanceMode::Baldwin)
	{
		NumBlocks = FMath::Clamp(NumBlocks, 1, SW_NUM_PERCEPT_BLOCKS);
		NumActions = FMath::Clamp(NumActions, 1, SW_NUM_BANDIT_ACTIONS);
		for (int32 B = 0; B < NumBlocks; ++B)
		{
			for (int32 A = 0; A < NumActions; ++A)
			{
				InnatePrior[B][A] += PriorSigma * GaussianFromStream(Rng);
			}
		}
	}
	Clamp();
}
