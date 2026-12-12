#include "SWStudyLog.h"
#include "SWAgent.h"
#include "SymbioticWorld.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "HAL/FileManager.h"

namespace
{
	void WriteHeader(const FString& Path, const FString& Header)
	{
		FFileHelper::SaveStringToFile(Header, *Path, FFileHelper::EEncodingOptions::ForceAnsi);
	}

	// q0_c0_forage ... : one column per (context, action) over the full 12 x 8 table.
	FString QHeader(const TCHAR* Prefix)
	{
		FString H;
		for (int32 C = 0; C < SW_MAX_CONTEXTS; ++C)
			for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
				H += FString::Printf(TEXT(",%s_c%d_%s"), Prefix, C, SWActionName(static_cast<ESWAction>(A)));
		return H;
	}
}

void FSWStudyLogger::Open(const FString& InDirectory, const FString& InRunId, int32 InSeed, ESWLearningMode InMode)
{
	Close();
	Directory = InDirectory;
	RunId = InRunId;
	Seed = InSeed;
	Mode = InMode;
	IFileManager::Get().MakeDirectory(*Directory, true);
	ExposurePath   = FPaths::Combine(Directory, TEXT("exposure.csv"));
	KillsPath      = FPaths::Combine(Directory, TEXT("kills.csv"));
	ChannelPath    = FPaths::Combine(Directory, TEXT("channel.csv"));
	LeviathansPath = FPaths::Combine(Directory, TEXT("leviathans.csv"));
	LifetimesPath  = FPaths::Combine(Directory, TEXT("lifetimes.csv"));
	EventsPath     = FPaths::Combine(Directory, TEXT("leviathan_events.csv"));
	WriteHeader(EventsPath, TEXT("run_id,seed,mode,sim_time,index,event,parent,n_after\n"));

	WriteHeader(ExposurePath, TEXT("run_id,seed,mode,sim_time,agent_id,species,generation,age,energy,x,y,in_hunted,group_size,dist_to_centroid,mean_member_dist,periphery_rank,nearest_leviathan,danger_true,danger_perceived,context,action,alpha,epsilon,social,env_effect,lambda,sheltered,hydration\n"));
	WriteHeader(KillsPath, TEXT("run_id,seed,mode,sim_time,agent_id,species,cause,killer,generation,age,energy,x,y,in_water,in_hunted,group_size,dist_to_centroid,mean_member_dist,periphery_rank,nearest_leviathan,n_in_water,n_hunted_eligible,danger_perceived,context,action,alpha,epsilon,social,env_effect,lambda,sheltered,hydration\n"));
	WriteHeader(ChannelPath, TEXT("run_id,seed,mode,sim_time,drought,n_lumen,n_tecton,water_lumen,water_tecton,hunted_lumen,hunted_tecton,hunted_eligible,in_sense,leviathans_ready,kills_predation,kills_cull,danger_true_frac,danger_perceived_frac,flee_share,mean_social_lumen,mean_social_tecton,mean_lambda"
		",prior_flee_b0,prior_flee_b1,prior_flee_b2,prior_flee_b3,prior_forage_b0,prior_forage_b1,prior_forage_b2,prior_forage_b3"
		",n_leviathans,mean_leviathan_energy,deaths_thirst,mean_hydration,sheltered_in_hunted\n"));
	WriteHeader(LeviathansPath, TEXT("run_id,seed,mode,sim_time,index,x,y,hunting,ready,kills,energy\n"));
	{
		FString H = TEXT("run_id,seed,mode,sim_time,agent_id,parent_id,species,generation,age,cause,decisions,alpha,epsilon,social,env_effect,lambda");
		for (int32 B = 0; B < SW_NUM_PERCEPT_BLOCKS; ++B)
			for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
				H += FString::Printf(TEXT(",prior_b%d_%s"), B, SWActionName(static_cast<ESWAction>(A)));
		H += QHeader(TEXT("q0"));
		H += QHeader(TEXT("q"));
		H += QHeader(TEXT("n"));
		H += TEXT("\n");
		WriteHeader(LifetimesPath, H);
	}
	bOpen = true;
	UE_LOG(LogSymbioticWorld, Log, TEXT("Predator study logs opened in %s"), *Directory);
}

void FSWStudyLogger::WriteSettings(const FSWRunSettings& S, int32 NumContexts, uint32 BanditActionMask)
{
	if (!bOpen) return;
	auto CullName = [](ESWCullMode M) { return M == ESWCullMode::Anywhere ? TEXT("Anywhere") : (M == ESWCullMode::Water ? TEXT("Water") : TEXT("Off")); };
	auto InhName = [](ESWInheritanceMode M) { return M == ESWInheritanceMode::Lamarckian ? TEXT("Lamarckian") : (M == ESWInheritanceMode::Baldwin ? TEXT("Baldwin") : TEXT("None")); };
	auto TgtName = [](ESWLeviathanTarget T) { return T == ESWLeviathanTarget::Lumen ? TEXT("Lumen") : (T == ESWLeviathanTarget::Tecton ? TEXT("Tecton") : TEXT("Both")); };
	FString Out = TEXT("key,value\n");
	Out += FString::Printf(TEXT("run_id,%s\nseed,%d\nmode,%s\n"), *RunId, Seed, SWModeName(Mode));
	Out += FString::Printf(TEXT("bLeviathan,%d\nLeviathanCount,%d\nLeviathanStrikeCooldown,%.3f\nLeviathanSenseRadius,%.1f\nLeviathanStrikeRadius,%.1f\nLeviathanTarget,%s\nbLeviathanHarmless,%d\nbLeviathanPauseInDrought,%d\n"),
		S.bLeviathan ? 1 : 0, S.LeviathanCount, S.LeviathanStrikeCooldown, S.LeviathanSenseRadius, S.LeviathanStrikeRadius, TgtName(S.LeviathanTarget),
		S.bLeviathanHarmless ? 1 : 0, S.bLeviathanPauseInDrought ? 1 : 0);
	Out += FString::Printf(TEXT("CullMode,%s\nCullRatePerMin,%.4f\nCullTarget,%s\nbCullCarryOver,%d\n"),
		CullName(S.CullMode), S.CullRatePerMin, TgtName(S.CullTarget), S.bCullCarryOver ? 1 : 0);
	Out += FString::Printf(TEXT("PerceptionLevel,%d\nDangerRadius,%.1f\nbDangerNullBit,%d\nDangerNullBitP,%.4f\nbFleeAction,%d\nNumContexts,%d\nBanditActionMask,%u\n"),
		S.PerceptionLevel, S.DangerRadius, S.bDangerNullBit ? 1 : 0, S.DangerNullBitP, S.bFleeAction ? 1 : 0, NumContexts, BanditActionMask);
	Out += FString::Printf(TEXT("bLeviathanEnergy,%d\nLeviathanMaxEnergy,%.2f\nLeviathanStartEnergy,%.2f\nLeviathanBurn,%.4f\nLeviathanChaseBurn,%.4f\nLeviathanKillGain,%.3f\nMaxLeviathans,%d\nMinLeviathans,%d\nLeviathanDroughtBurnScale,%.3f\n"),
		S.bLeviathanEnergy ? 1 : 0, S.LeviathanMaxEnergy, S.LeviathanStartEnergy, S.LeviathanBurn, S.LeviathanChaseBurn, S.LeviathanKillGain, S.MaxLeviathans, S.MinLeviathans,
		S.LeviathanDroughtBurnScale);
	Out += FString::Printf(TEXT("bThirst,%d\nMaxHydration,%.2f\nThirstRate,%.4f\nDrinkRate,%.3f\nDrinkBelow,%.3f\nWeightHydration,%.3f\n"),
		S.bThirst ? 1 : 0, S.MaxHydration, S.ThirstRate, S.DrinkRate, S.DrinkBelow, S.WeightHydration);
	Out += FString::Printf(TEXT("bTectonFords,%d\nFordRadius,%.1f\nFordCoverMin,%.3f\nbTraceFields,%d\n"),
		S.bTectonFords ? 1 : 0, S.FordRadius, S.FordCoverMin, S.bTraceFields ? 1 : 0);
	Out += FString::Printf(TEXT("InheritanceMode,%s\nLambdaSigma,%.4f\nInnatePriorSigma,%.4f\nFounderLambda,%.4f\n"),
		InhName(S.InheritanceMode), S.LambdaSigma, S.InnatePriorSigma, S.FounderGenome.Lambda);
	Out += FString::Printf(TEXT("PatchRegenPerSec,%.3f\nMaxLumen,%d\nMaxTecton,%d\nMaxPopulation,%d\nMutationSigma,%.4f\nStudyLogInterval,%.3f\nStudyGroupRadius,%.1f\n"),
		S.PatchRegenPerSec, S.MaxLumen, S.MaxTecton, S.MaxPopulation, S.MutationSigma, S.StudyLogInterval, S.StudyGroupRadius);
	FFileHelper::SaveStringToFile(Out, *FPaths::Combine(Directory, TEXT("study_settings.csv")), FFileHelper::EEncodingOptions::ForceAnsi);
}

void FSWStudyLogger::Close()
{
	if (!bOpen) return;
	Flush();
	bOpen = false;
}

void FSWStudyLogger::LogExposure(float SimTime, const ASWAgent& A, bool bInHunted, const FSWGroupInfo& G, float NearestLeviathan, bool bDangerTrue, bool bSheltered)
{
	if (!bOpen) return;
	const FSWGenome& Gn = A.GetGenome();
	const FVector L = A.GetActorLocation();
	ExposureBuf.Add(FString::Printf(TEXT("%s,%d,%s,%.2f,%d,%s,%d,%.2f,%.3f,%.0f,%.0f,%d,%d,%.0f,%.0f,%.3f,%.0f,%d,%d,%d,%s,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%.2f\n"),
		*RunId, Seed, SWModeName(Mode), SimTime, A.GetAgentId(), SWSpeciesName(A.GetSpecies()), A.GetGeneration(), A.GetAge(), A.GetEnergy(),
		L.X, L.Y, bInHunted ? 1 : 0, G.GroupSize, G.DistToCentroid, G.MeanMemberDist, G.PeripheryRank,
		NearestLeviathan < 1.e8f ? NearestLeviathan : -1.f, bDangerTrue ? 1 : 0, A.GetPercept().bDangerPerceived ? 1 : 0,
		A.GetCurrentContext(), SWActionName(A.GetCurrentAction()), Gn.Alpha, Gn.Epsilon, Gn.Social, Gn.EnvEffect, Gn.Lambda,
		bSheltered ? 1 : 0, A.GetHydration()));
	if (ExposureBuf.Num() >= 4000) Append(ExposurePath, ExposureBuf);
}

void FSWStudyLogger::LogKill(float SimTime, const ASWAgent& A, const TCHAR* Cause, int32 Killer, bool bInHunted, const FSWGroupInfo& G,
                             float NearestLeviathan, int32 NInWater, int32 NHuntedEligible, bool bSheltered)
{
	if (!bOpen) return;
	const FSWGenome& Gn = A.GetGenome();
	const FVector L = A.GetActorLocation();
	KillsBuf.Add(FString::Printf(TEXT("%s,%d,%s,%.2f,%d,%s,%s,%d,%d,%.2f,%.3f,%.0f,%.0f,%d,%d,%d,%.0f,%.0f,%.3f,%.0f,%d,%d,%d,%d,%s,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%.2f\n"),
		*RunId, Seed, SWModeName(Mode), SimTime, A.GetAgentId(), SWSpeciesName(A.GetSpecies()), Cause, Killer, A.GetGeneration(), A.GetAge(), A.GetEnergy(),
		L.X, L.Y, A.IsInWater() ? 1 : 0, bInHunted ? 1 : 0, G.GroupSize, G.DistToCentroid, G.MeanMemberDist, G.PeripheryRank,
		NearestLeviathan < 1.e8f ? NearestLeviathan : -1.f, NInWater, NHuntedEligible, A.GetPercept().bDangerPerceived ? 1 : 0,
		A.GetCurrentContext(), SWActionName(A.GetCurrentAction()), Gn.Alpha, Gn.Epsilon, Gn.Social, Gn.EnvEffect, Gn.Lambda,
		bSheltered ? 1 : 0, A.GetHydration()));
	// Kill rows are few and are what an interrupted run is analysed by: flush them early.
	if (KillsBuf.Num() >= 50) Append(KillsPath, KillsBuf);
}

void FSWStudyLogger::LogChannel(float SimTime, const FSWChannelRow& R)
{
	if (!bOpen) return;
	FString Row = FString::Printf(TEXT("%s,%d,%s,%.2f,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f"),
		*RunId, Seed, SWModeName(Mode), SimTime, R.bDrought ? 1 : 0, R.N[0], R.N[1], R.InWater[0], R.InWater[1], R.InHunted[0], R.InHunted[1],
		R.HuntedEligible, R.InSense, R.LeviathansReady, R.KillsPredation, R.KillsCull,
		R.DangerTrueFrac, R.DangerPerceivedFrac, R.FleeShare, R.MeanSocial[0], R.MeanSocial[1], R.MeanLambda);
	for (int32 B = 0; B < SW_NUM_PERCEPT_BLOCKS; ++B) Row += FString::Printf(TEXT(",%.4f"), R.MeanPriorFlee[B]);
	for (int32 B = 0; B < SW_NUM_PERCEPT_BLOCKS; ++B) Row += FString::Printf(TEXT(",%.4f"), R.MeanPriorForage[B]);
	Row += FString::Printf(TEXT(",%d,%.3f,%d,%.3f,%d\n"), R.NLeviathans, R.MeanLeviathanEnergy, R.DeathsThirst, R.MeanHydration, R.ShelteredInHunted);
	ChannelBuf.Add(MoveTemp(Row));
	if (ChannelBuf.Num() >= 300) Append(ChannelPath, ChannelBuf);
}

void FSWStudyLogger::LogLeviathan(float SimTime, int32 Index, const FVector& Loc, bool bHunting, bool bReady, int32 Kills, float Energy)
{
	if (!bOpen) return;
	LeviathansBuf.Add(FString::Printf(TEXT("%s,%d,%s,%.2f,%d,%.0f,%.0f,%d,%d,%d,%.2f\n"),
		*RunId, Seed, SWModeName(Mode), SimTime, Index, Loc.X, Loc.Y, bHunting ? 1 : 0, bReady ? 1 : 0, Kills, Energy));
	if (LeviathansBuf.Num() >= 300) Append(LeviathansPath, LeviathansBuf);
}

void FSWStudyLogger::LogLeviathanEvent(float SimTime, int32 Index, const TCHAR* Event, int32 Parent, int32 NAfter)
{
	if (!bOpen) return;
	// Rare: written at once, so the record survives an interrupted run.
	const FString Row = FString::Printf(TEXT("%s,%d,%s,%.2f,%d,%s,%d,%d\n"), *RunId, Seed, SWModeName(Mode), SimTime, Index, Event, Parent, NAfter);
	FFileHelper::SaveStringToFile(Row, *EventsPath, FFileHelper::EEncodingOptions::ForceAnsi, &IFileManager::Get(), FILEWRITE_Append);
}

void FSWStudyLogger::LogLifetime(float SimTime, const ASWAgent& A, const TCHAR* Cause)
{
	if (!bOpen) return;
	const FSWGenome& Gn = A.GetGenome();
	FString Row = FString::Printf(TEXT("%s,%d,%s,%.2f,%d,%d,%s,%d,%.2f,%s,%d,%.4f,%.4f,%.4f,%.4f,%.4f"),
		*RunId, Seed, SWModeName(Mode), SimTime, A.GetAgentId(), A.GetParentId(), SWSpeciesName(A.GetSpecies()), A.GetGeneration(), A.GetAge(), Cause,
		A.GetDecisionCount(), Gn.Alpha, Gn.Epsilon, Gn.Social, Gn.EnvEffect, Gn.Lambda);
	Row.Reserve(Row.Len() + 2400);
	for (int32 B = 0; B < SW_NUM_PERCEPT_BLOCKS; ++B)
		for (int32 Act = 0; Act < SW_NUM_BANDIT_ACTIONS; ++Act)
			Row += FString::Printf(TEXT(",%.4f"), Gn.InnatePrior[B][Act]);
	const FSWContextualBandit& Q0 = A.GetInitialBandit();
	const FSWContextualBandit& Q1 = A.GetBandit();
	for (int32 C = 0; C < SW_MAX_CONTEXTS; ++C)
		for (int32 Act = 0; Act < SW_NUM_BANDIT_ACTIONS; ++Act)
			Row += FString::Printf(TEXT(",%.4f"), Q0.Q[C][Act]);
	for (int32 C = 0; C < SW_MAX_CONTEXTS; ++C)
		for (int32 Act = 0; Act < SW_NUM_BANDIT_ACTIONS; ++Act)
			Row += FString::Printf(TEXT(",%.4f"), Q1.Q[C][Act]);
	for (int32 C = 0; C < SW_MAX_CONTEXTS; ++C)
		for (int32 Act = 0; Act < SW_NUM_BANDIT_ACTIONS; ++Act)
			Row += FString::Printf(TEXT(",%d"), Q1.Visits[C][Act]);
	Row += TEXT("\n");
	LifetimesBuf.Add(MoveTemp(Row));
	if (LifetimesBuf.Num() >= 200) Append(LifetimesPath, LifetimesBuf);
}

void FSWStudyLogger::Append(const FString& Path, TArray<FString>& Buf)
{
	if (Buf.Num() == 0) return;
	FString Blob;
	Blob.Reserve(Buf.Num() * 200);
	for (const FString& L : Buf) Blob += L;
	FFileHelper::SaveStringToFile(Blob, *Path, FFileHelper::EEncodingOptions::ForceAnsi, &IFileManager::Get(), FILEWRITE_Append);
	Buf.Reset();
}

void FSWStudyLogger::Flush()
{
	Append(ExposurePath, ExposureBuf);
	Append(KillsPath, KillsBuf);
	Append(ChannelPath, ChannelBuf);
	Append(LeviathansPath, LeviathansBuf);
	Append(LifetimesPath, LifetimesBuf);
}
