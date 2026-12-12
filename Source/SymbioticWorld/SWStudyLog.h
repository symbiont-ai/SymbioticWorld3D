#pragma once

#include "CoreMinimal.h"
#include "SWTypes.h"

class ASWAgent;

// ---------------------------------------------------------------------------
// FSWStudyLogger — the predator study's extra CSV files (docs/PREDATOR_STUDY.md).
//
// Written only with Settings.bStudyLogs, next to agents.csv & co. in the run directory. Pure
// observation: the manager computes every value from state it already holds, nothing here draws
// from any stream or changes the simulation, so a run with the study logs on is the same run as
// with them off.
//
//   exposure.csv    every StudyLogInterval s, one row per organism standing in the water: where it
//                   is, its group, the nearest Leviathan, its genome and context. The denominator
//                   of every per-capita risk (H3): who was at risk, in what group, for how long.
//   kills.csv       one row per predation or cull death, with the victim's group geometry at the
//                   moment of death (group size, distance to the group centroid, periphery rank).
//   channel.csv     every StudyLogInterval s: how many prey stand in the hunted water, how many are
//                   within each Leviathan's sense radius, cumulative kills by cause, danger-bit
//                   rates and population means of the inherited extras. The functional response (H1)
//                   is kills per window against prey in the hunted water.
//   leviathans.csv  every StudyLogInterval s, one row per Leviathan: position, hunting, ready, energy.
//   leviathan_events.csv  hungry predator only: one row per Leviathan birth or starvation.
//   lifetimes.csv   one row per death of any cause: genome (with lambda and the 32 innate priors),
//                   the full 12 x 8 Q table at birth and at death, and the visit counts. H4/H5.
//   study_settings.csv  key,value: the settings that define the run's arm, written once at start, so
//                   Analysis/predator_study.py can group runs into arms without being told.
// ---------------------------------------------------------------------------

// Geometry of one in-water organism's group, computed by the manager.
struct FSWGroupInfo
{
	int32 GroupSize = 1;          // itself + in-water organisms within StudyGroupRadius
	float DistToCentroid = 0.f;   // uu, from the group's centroid (itself included)
	float MeanMemberDist = 0.f;   // uu, mean over the group's members of their distance to that centroid
	float PeripheryRank = 0.f;    // share of the other members strictly closer to the centroid (1 = outermost)
};

struct FSWChannelRow
{
	bool bDrought = false;
	int32 N[2] = { 0, 0 };              // living, [Lumen, Tecton]
	int32 InWater[2] = { 0, 0 };
	int32 InHunted[2] = { 0, 0 };       // in the water the Leviathan hunts (main channel band)
	int32 HuntedEligible = 0;           // InHunted filtered by LeviathanTarget
	int32 InSense = 0;                  // sum over Leviathans of eligible prey within LeviathanSenseRadius
	int32 LeviathansReady = 0;          // strike cooldown elapsed (and not paused by a drought)
	int32 KillsPredation = 0;           // cumulative since run start
	int32 KillsCull = 0;                // cumulative since run start
	float DangerTrueFrac = 0.f;         // living organisms with a Leviathan within DangerRadius
	float DangerPerceivedFrac = 0.f;    // living organisms whose context danger bit was set at their last decision
	float FleeShare = 0.f;              // living organisms currently fleeing
	float MeanSocial[2] = { 0.f, 0.f };
	float MeanLambda = 0.f;
	float MeanPriorFlee[SW_NUM_PERCEPT_BLOCKS] = { 0.f, 0.f, 0.f, 0.f };     // innate prior of flee per block
	float MeanPriorForage[SW_NUM_PERCEPT_BLOCKS] = { 0.f, 0.f, 0.f, 0.f };   // innate prior of forage per block
	int32 NLeviathans = 0;              // living Leviathans (changes with the hungry predator)
	float MeanLeviathanEnergy = 0.f;
	int32 DeathsThirst = 0;             // cumulative
	float MeanHydration = 0.f;
	int32 ShelteredInHunted = 0;        // in the hunted water but under Tecton reed beds
};

class FSWStudyLogger
{
public:
	void Open(const FString& Directory, const FString& RunId, int32 Seed, ESWLearningMode Mode);
	// study_settings.csv; call once after Open.
	void WriteSettings(const FSWRunSettings& S, int32 NumContexts, uint32 BanditActionMask);
	void Close();
	bool IsOpen() const { return bOpen; }

	void LogExposure(float SimTime, const ASWAgent& A, bool bInHunted, const FSWGroupInfo& G, float NearestLeviathan, bool bDangerTrue, bool bSheltered);
	void LogKill(float SimTime, const ASWAgent& A, const TCHAR* Cause, int32 Killer, bool bInHunted, const FSWGroupInfo& G,
	             float NearestLeviathan, int32 NInWater, int32 NHuntedEligible, bool bSheltered);
	void LogChannel(float SimTime, const FSWChannelRow& R);
	void LogLeviathan(float SimTime, int32 Index, const FVector& Loc, bool bHunting, bool bReady, int32 Kills, float Energy);
	// Hungry predator: Event = "birth" (Parent = the parent's index) or "starved" (Parent = -1); NAfter = Leviathans after it.
	void LogLeviathanEvent(float SimTime, int32 Index, const TCHAR* Event, int32 Parent, int32 NAfter);
	void LogLifetime(float SimTime, const ASWAgent& A, const TCHAR* Cause);

	void Flush();

private:
	bool bOpen = false;
	FString RunId;
	int32 Seed = 0;
	ESWLearningMode Mode = ESWLearningMode::LearningEvolution;
	FString Directory;
	FString ExposurePath, KillsPath, ChannelPath, LeviathansPath, LifetimesPath, EventsPath;
	TArray<FString> ExposureBuf, KillsBuf, ChannelBuf, LeviathansBuf, LifetimesBuf;

	void Append(const FString& Path, TArray<FString>& Buf);
};
