#include "SWLearner.h"

FSWContextualBandit::FSWContextualBandit()
{
	for (int32 C = 0; C < SW_MAX_CONTEXTS; ++C)
	{
		for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
		{
			Q[C][A] = 0.f;
			Visits[C][A] = 0;
		}
	}
}

void FSWContextualBandit::InitRandom(FRandomStream& Rng, float QInitMax, int32 NumContexts, int32 NumActions)
{
	NumContexts = FMath::Clamp(NumContexts, 1, SW_MAX_CONTEXTS);
	NumActions = FMath::Clamp(NumActions, 1, SW_NUM_BANDIT_ACTIONS);
	for (int32 C = 0; C < SW_MAX_CONTEXTS; ++C)
	{
		for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
		{
			// Context-major, active cells only: the default 3 x 7 draws are unchanged in number and order.
			Q[C][A] = (C < NumContexts && A < NumActions) ? Rng.FRandRange(0.f, QInitMax) : 0.f;
			Visits[C][A] = 0;
		}
	}
}

ESWAction FSWContextualBandit::Greedy(int32 Context, uint32 FeasibleMask) const
{
	Context = FMath::Clamp(Context, 0, SW_MAX_CONTEXTS - 1);
	int32 Best = -1;
	float BestV = -TNumericLimits<float>::Max();
	for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
	{
		if (!IsFeasible(FeasibleMask, static_cast<ESWAction>(A))) continue;
		if (Q[Context][A] > BestV)
		{
			BestV = Q[Context][A];
			Best = A;
		}
	}
	return Best < 0 ? ESWAction::Rest : static_cast<ESWAction>(Best);
}

ESWAction FSWContextualBandit::Select(int32 Context, uint32 FeasibleMask, float Epsilon, FRandomStream& Rng, bool& bOutExplored) const
{
	Context = FMath::Clamp(Context, 0, SW_MAX_CONTEXTS - 1);
	bOutExplored = false;

	// Collect feasible actions. Flee (index 7) is only ever feasible with Settings.bFleeAction, so
	// with the default settings this list, and every draw below, is what it always was.
	int32 Feasible[SW_NUM_BANDIT_ACTIONS];
	int32 N = 0;
	for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
	{
		if (IsFeasible(FeasibleMask, static_cast<ESWAction>(A))) Feasible[N++] = A;
	}
	if (N == 0) return ESWAction::Rest;
	if (N == 1) return static_cast<ESWAction>(Feasible[0]);

	if (Rng.FRand() < Epsilon)
	{
		bOutExplored = true;
		return static_cast<ESWAction>(Feasible[Rng.RandRange(0, N - 1)]);
	}
	return Greedy(Context, FeasibleMask);
}

void FSWContextualBandit::Update(int32 Context, ESWAction Action, float Reward, float Alpha)
{
	Context = FMath::Clamp(Context, 0, SW_MAX_CONTEXTS - 1);
	const int32 A = static_cast<int32>(Action);
	if (A < 0 || A >= SW_NUM_BANDIT_ACTIONS) return;
	Q[Context][A] += Alpha * (Reward - Q[Context][A]);
	Visits[Context][A]++;
}
