#include "SWWorldManager.h"
#include "SWAgent.h"
#include "SWResourcePatch.h"
#include "SWEnvironment.h"
#include "SWLeviathan.h"
#include "SWScientistAvatar.h"
#include "SWCameraPawn.h"
#include "SWKillMark.h"
#include "SWProcMesh.h"
#include "SymbioticWorld.h"
#include "EngineUtils.h"
#include "Engine/World.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/DateTime.h"
#include "Misc/Paths.h"
#include "Misc/FileHelper.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "HAL/PlatformMisc.h"
#include "GameFramework/PlayerController.h"
#include "UnrealClient.h"
#include "UObject/UnrealType.h"

ASWWorldManager::ASWWorldManager()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.TickGroup = TG_PrePhysics;

	// Species defaults. Lumen: fast, short-lived, eats Resource A.
	LumenParams.MoveSpeed = 350.f;
	LumenParams.MaxEnergy = 100.f;
	LumenParams.StartEnergy = 60.f;
	LumenParams.BasalBurn = 0.9f;
	LumenParams.MoveBurn = 1.2f;
	LumenParams.SignalBurn = 1.0f;
	LumenParams.ForageRate = 7.0f;
	LumenParams.ForageRadius = 220.f;
	LumenParams.SenseRange = 1600.f;
	LumenParams.NeighbourRange = 900.f;
	LumenParams.CrowdRadius = 250.f;
	LumenParams.MaxAge = 150.f;
	LumenParams.MinReproAge = 20.f;
	LumenParams.ReproThreshold = 78.f;
	LumenParams.ReproCost = 40.f;
	LumenParams.MeshScale = 1.2f;
	LumenParams.GroundOffset = 0.f;
	LumenParams.PickRadius = 85.f;
	LumenParams.GaitFrequency = 3.6f;
	LumenParams.GaitAmplitude = 4.f;
	LumenParams.Color = FLinearColor(0.10f, 0.85f, 1.0f);
	LumenParams.PreferredResourceType = 0;

	// Tecton: slow, long-lived, big, eats Resource B. No terrain modification yet (P1).
	TectonParams.MoveSpeed = 140.f;
	TectonParams.MaxEnergy = 160.f;
	TectonParams.StartEnergy = 100.f;
	TectonParams.BasalBurn = 0.5f;
	TectonParams.MoveBurn = 0.6f;
	TectonParams.SignalBurn = 0.5f;
	TectonParams.ForageRate = 3.5f;        // 2026-09-11: 5 -> 3.5, the Tecton boom was intake-driven (DESIGN.md §6)
	TectonParams.ForageRadius = 600.f;     // 2026-09-11: an 11 m animal grazes from 6 m out, so a herd stands around a patch, not on it
	TectonParams.SenseRange = 2200.f;
	TectonParams.NeighbourRange = 1200.f;
	TectonParams.CrowdRadius = 900.f;      // 2026-09-11: avoid is feasible before the plated bodies overlap
	TectonParams.MaxAge = 260.f;           // 2026-09-11: 300 -> 260 with 10 B patches caps the herd near 60 (DESIGN.md §6)
	TectonParams.MinReproAge = 100.f;      // 2026-09-11: 50 -> 100 and 130 -> 145 slow the Tecton boom without a founder gap (DESIGN.md §6b)
	TectonParams.ReproThreshold = 145.f;
	TectonParams.ReproCost = 60.f;
	TectonParams.MeshScale = 0.75f;
	TectonParams.GroundOffset = 0.f;
	TectonParams.PickRadius = 150.f;
	TectonParams.GaitFrequency = 1.1f;
	TectonParams.GaitAmplitude = 6.f;
	TectonParams.Color = FLinearColor(1.0f, 0.55f, 0.10f);
	TectonParams.PreferredResourceType = 1;
}

float ASWWorldManager::GetDroughtWaterDrop() const
{
	return Environment ? Look.DroughtWaterDrop * Environment->GetDroughtFactor() : 0.f;
}

float ASWWorldManager::GetGroundZ(float X, float Y) const
{
	return SWProc::GroundZ(Look, X, Y, GetDroughtWaterDrop());
}

ASWWorldManager* ASWWorldManager::Get(UWorld* World)
{
	if (!World) return nullptr;
	for (TActorIterator<ASWWorldManager> It(World); It; ++It)
	{
		return *It;
	}
	return nullptr;
}

void ASWWorldManager::BeginPlay()
{
	Super::BeginPlay();
	ApplyCommandLineOverrides();
	InitPolicyServers();   // -SWPolicy entries + the server list file (docs/POLICY_API.md)
	InitControlFile();     // live control file: existing lines are skipped, new ones executed (docs/CONTROL_FILE.md)
	StartRun();
}

void ASWWorldManager::EndPlay(const EEndPlayReason::Type Reason)
{
	DestroyScientistAvatars();
	PolicyClient.Shutdown();
	Study.Close();
	Logger.Close();
	Super::EndPlay(Reason);
}

// ---------------------------------------------------------------------------
// Embodied field-team avatars (visual only; docs/POLICY_API.md "scientists")
// ---------------------------------------------------------------------------

void ASWWorldManager::DestroyScientistAvatars()
{
	for (ASWScientistAvatar* A : ScientistAvatars) if (IsValid(A)) A->Destroy();
	ScientistAvatars.Empty();
	ScientistStampSeen = 0;   // the next non-stale frame re-applies the bridge's current team (V off -> on)
}

void ASWWorldManager::UpdateScientistAvatars(float DeltaSeconds)
{
	if (!Look.bScientistAvatars || !PolicyClient.HasServers())
	{
		if (ScientistAvatars.Num() > 0) DestroyScientistAvatars();
		return;
	}

	// New team report: (re)position everyone, spawn newcomers, retire names no longer reported.
	// Spawn count is capped at the parser's 16 so a misbehaving bridge cannot flood the world with actors.
	if (PolicyClient.GetScientistStamp() != ScientistStampSeen)
	{
		ScientistStampSeen = PolicyClient.GetScientistStamp();
		ScientistLastPingSim = SimTime;
		const TArray<FSWScientistPing>& Pings = PolicyClient.GetScientistPings();
		for (int32 i = ScientistAvatars.Num() - 1; i >= 0; --i)
		{
			ASWScientistAvatar* A = ScientistAvatars[i];
			bool bReported = false;
			if (IsValid(A))
			{
				for (const FSWScientistPing& P : Pings) if (P.Name == A->GetScientistName()) { bReported = true; break; }
			}
			if (!bReported)
			{
				if (IsValid(A)) A->Destroy();
				ScientistAvatars.RemoveAt(i);
			}
		}
		for (int32 i = 0; i < Pings.Num(); ++i)
		{
			ASWScientistAvatar* Avatar = nullptr;
			for (ASWScientistAvatar* A : ScientistAvatars)
				if (IsValid(A) && A->GetScientistName() == Pings[i].Name) { Avatar = A; break; }
			if (!Avatar)
			{
				if (ScientistAvatars.Num() >= 16) break;
				Avatar = GetWorld()->SpawnActor<ASWScientistAvatar>();
				if (!Avatar) continue;
				Avatar->Init(this, Pings[i].Name, ScientistAvatars.Num());
				ScientistAvatars.Add(Avatar);
				UE_LOG(LogSymbioticWorld, Log, TEXT("Field team: %s joined as %s (%d avatars)"),
					*Pings[i].Name, Avatar->HasMannequin() ? TEXT("mannequin") : TEXT("cylinder"), ScientistAvatars.Num());
			}
			Avatar->SetTargetXY(Pings[i].X, Pings[i].Y);
		}
	}

	// Stale bridge (lab gone, or a plain observer without --embody): hide, keep. Measured on the logical
	// clock, so a paused world keeps its team visible and the threshold follows the time scale.
	const bool bStale = ScientistLastPingSim < 0.f || SimTime - ScientistLastPingSim > 20.f;
	for (ASWScientistAvatar* A : ScientistAvatars)
		if (IsValid(A) && A->IsHidden() != bStale) A->SetActorHiddenInGame(bStale);
	if (bStale) return;

	for (ASWScientistAvatar* A : ScientistAvatars)
		if (IsValid(A)) A->UpdateVisual(DeltaSeconds);
}

void ASWWorldManager::ApplyCommandLineOverrides()
{
	int32 SeedOverride = 0;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWSeed="), SeedOverride))
	{
		Settings.Seed = SeedOverride;
	}
	FString ModeStr;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWMode="), ModeStr))
	{
		ModeStr = ModeStr.ToUpper();
		if (ModeStr.StartsWith(TEXT("A"))) Settings.Mode = ESWLearningMode::LearningOff;
		else if (ModeStr.StartsWith(TEXT("B"))) Settings.Mode = ESWLearningMode::LearningOn;
		else if (ModeStr.StartsWith(TEXT("C"))) Settings.Mode = ESWLearningMode::LearningEvolution;
		else if (ModeStr.StartsWith(TEXT("N"))) Settings.Mode = ESWLearningMode::NeutralControl;
	}
	float ScaleOverride = 0.f;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWSpeed="), ScaleOverride) && ScaleOverride > 0.f)
	{
		TimeScale = FMath::Clamp(ScaleOverride, 0.f, 1000.f);
	}
	float DurationOverride = 0.f;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWDuration="), DurationOverride) && DurationOverride > 0.f)
	{
		QuitAtSimTime = DurationOverride;
	}
	bool bNoLogs = false;
	if (FParse::Bool(FCommandLine::Get(), TEXT("SWNoLogs="), bNoLogs) && bNoLogs)
	{
		Settings.bWriteLogs = false;
	}
	FString SetSpec;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWSet="), SetSpec))
	{
		ApplyParameterOverrides(SetSpec);
	}
	// External policy servers. FParse::Value stops at ',' and -SWSet owns ';', so the value uses '|' and '='.
	FString PolicySpec;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWPolicy="), PolicySpec))
	{
		Settings.PolicyServers = PolicySpec;
	}
	int32 PolicyTimeout = 0;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWPolicyTimeoutMs="), PolicyTimeout) && PolicyTimeout > 0)
	{
		Settings.PolicyTimeoutMs = PolicyTimeout;
	}
	float PolicyShare = 0.f;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWPolicyShare="), PolicyShare))
	{
		Settings.PolicyShare = FMath::Clamp(PolicyShare, 0.f, 1.f);
	}
	// Server list file watched while the sim runs (run_sim: --policy-file). Also reachable as -SWSet Settings.PolicyServerFile=...
	FString PolicyFile;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWPolicyFile="), PolicyFile))
	{
		Settings.PolicyServerFile = PolicyFile.TrimStartAndEnd().TrimQuotes();
	}
	// Live control file watched while the sim runs (run_sim: --control-file). Also reachable as -SWSet Settings.ControlFile=...
	FString ControlFile;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWControlFile="), ControlFile))
	{
		Settings.ControlFile = ControlFile.TrimStartAndEnd().TrimQuotes();
	}
	bool bAuto = false;
	if (FParse::Bool(FCommandLine::Get(), TEXT("SWAutoSelect="), bAuto) && bAuto)
	{
		bAutoSelect = true;
	}
	FString ShotSpec;
	if (FParse::Value(FCommandLine::Get(), TEXT("SWShot="), ShotSpec))
	{
		// FParse::Value stops at commas, so the separator is ':' (Tools/run_sim.py converts).
		TArray<FString> Parts;
		ShotSpec.ReplaceInline(TEXT(","), TEXT(":"));
		ShotSpec.ParseIntoArray(Parts, TEXT(":"), true);
		for (const FString& P : Parts) ScreenshotTimes.Add(FCString::Atof(*P));
		ScreenshotTimes.Sort();
		NextScreenshotIdx = 0;
	}
}

bool ASWWorldManager::SetStructPropertyByName(UScriptStruct* StructType, void* StructPtr, const FString& Name, const FString& Value)
{
	FProperty* Prop = StructType->FindPropertyByName(FName(*Name));
	if (!Prop)
	{
		UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: no property '%s' on %s"), *Name, *StructType->GetName());
		return false;
	}
	void* ValuePtr = Prop->ContainerPtrToValuePtr<void>(StructPtr);
	if (FFloatProperty* F = CastField<FFloatProperty>(Prop))       { F->SetPropertyValue(ValuePtr, FCString::Atof(*Value)); }
	else if (FDoubleProperty* D = CastField<FDoubleProperty>(Prop)) { D->SetPropertyValue(ValuePtr, FCString::Atod(*Value)); }
	else if (FIntProperty* I = CastField<FIntProperty>(Prop))       { I->SetPropertyValue(ValuePtr, FCString::Atoi(*Value)); }
	else if (FBoolProperty* B = CastField<FBoolProperty>(Prop))     { B->SetPropertyValue(ValuePtr, Value.ToBool()); }
	else if (FStrProperty* Str = CastField<FStrProperty>(Prop))     { Str->SetPropertyValue(ValuePtr, Value); }
	else if (FStructProperty* StructProp = CastField<FStructProperty>(Prop))
	{
		if (StructProp->Struct == TBaseStructure<FLinearColor>::Get())
		{
			// "r:g:b" or "r:g:b:a" (':' because FParse::Value stops at ',')
			TArray<FString> Parts; Value.ParseIntoArray(Parts, TEXT(":"), true);
			if (Parts.Num() < 3) { UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: colour '%s' needs r:g:b"), *Name); return false; }
			FLinearColor C(FCString::Atof(*Parts[0]), FCString::Atof(*Parts[1]), FCString::Atof(*Parts[2]), Parts.Num() > 3 ? FCString::Atof(*Parts[3]) : 1.f);
			*static_cast<FLinearColor*>(ValuePtr) = C;
		}
		else { UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: unsupported struct for '%s'"), *Name); return false; }
	}
	else if (FEnumProperty* E = CastField<FEnumProperty>(Prop))
	{
		const int64 V = E->GetEnum()->GetValueByNameString(Value);
		if (V == INDEX_NONE) { UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: bad enum value '%s' for %s"), *Value, *Name); return false; }
		E->GetUnderlyingProperty()->SetIntPropertyValue(ValuePtr, V);
	}
	// UHT reflects a `UENUM enum class : uint8` UPROPERTY as an FByteProperty carrying an
	// Enum pointer, NOT as an FEnumProperty (that one is for wider underlying types), so
	// without this branch Settings.Mode and Settings.LeviathanTarget fall through to
	// "unsupported" and -SWSet silently does nothing. Accepts a name or a number.
	else if (FByteProperty* By = CastField<FByteProperty>(Prop))
	{
		if (UEnum* En = By->Enum)
		{
			int64 V = En->GetValueByNameString(Value);
			if (V == INDEX_NONE && Value.IsNumeric()) V = FCString::Atoi64(*Value);
			if (V == INDEX_NONE) { UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: bad enum value '%s' for %s"), *Value, *Name); return false; }
			By->SetPropertyValue(ValuePtr, static_cast<uint8>(V));
		}
		else
		{
			By->SetPropertyValue(ValuePtr, static_cast<uint8>(FCString::Atoi(*Value)));
		}
	}
	else
	{
		UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: unsupported property type for '%s'"), *Name);
		return false;
	}
	UE_LOG(LogSymbioticWorld, Log, TEXT("SWSet: %s.%s = %s"), *StructType->GetName(), *Name, *Value);
	return true;
}

int32 ASWWorldManager::ApplyParameterOverrides(const FString& Spec, int32* OutRequested)
{
	TArray<FString> Items;
	Spec.ParseIntoArray(Items, TEXT(";"), true);
	int32 Requested = 0, Applied = 0;
	for (FString Item : Items)
	{
		Item.TrimStartAndEndInline();
		if (Item.IsEmpty()) continue;
		Requested++;
		FString Key, Value;
		if (!Item.Split(TEXT("="), &Key, &Value)) { UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: '%s' is not Scope.Field=value"), *Item); continue; }
		Key.TrimStartAndEndInline();
		Value.TrimStartAndEndInline();
		FString Scope, Name;
		if (!Key.Split(TEXT("."), &Scope, &Name)) { Scope = TEXT("Settings"); Name = Key; }
		Scope = Scope.ToLower();
		bool bOk = false;
		if (Scope == TEXT("settings"))     bOk = SetStructPropertyByName(FSWRunSettings::StaticStruct(),   &Settings,     Name, Value);
		else if (Scope == TEXT("lumen"))   bOk = SetStructPropertyByName(FSWSpeciesParams::StaticStruct(), &LumenParams,  Name, Value);
		else if (Scope == TEXT("tecton"))  bOk = SetStructPropertyByName(FSWSpeciesParams::StaticStruct(), &TectonParams, Name, Value);
		else if (Scope == TEXT("genome") || Scope == TEXT("founder"))
			bOk = SetStructPropertyByName(FSWGenome::StaticStruct(), &Settings.FounderGenome, Name, Value);
		else if (Scope == TEXT("look"))
			bOk = SetStructPropertyByName(FSWLookSettings::StaticStruct(), &Look, Name, Value);
		else UE_LOG(LogSymbioticWorld, Warning, TEXT("SWSet: unknown scope '%s' (use Settings/Lumen/Tecton/Genome/Look)"), *Scope);
		if (bOk) Applied++;
	}
	if (OutRequested) *OutRequested = Requested;
	return Applied;
}

// ---------------------------------------------------------------------------
// Run lifecycle
// ---------------------------------------------------------------------------

void ASWWorldManager::StartRun()
{
	ClearWorld();

	Rng.Initialize(Settings.Seed);
	SimTime = 0.f;
	Accumulator = 0.f;
	Births = Deaths = DeathsStarvation = DeathsPredation = 0;
	DeathsPredationBySpecies[0] = DeathsPredationBySpecies[1] = 0;
	NextAgentId = 1;
	bDrought = false;
	NeutralBirthTimer = AgentLogTimer = PopLogTimer = StatsTimer = 0.f;
	ExtDecisions[0] = ExtDecisions[1] = ExtFallbacks[0] = ExtFallbacks[1] = 0;
	RiverCrossings[0] = RiverCrossings[1] = 0;
	ActiveBank = 0;
	BankCycleStartStep = -1;
	BankCycleClockSteps = 0;
	BankCyclePhaseStep = 0;
	BankCyclePhaseBank = 0;
	BankCycleLastDt = 0.f;
	ExternalCount = 0;
	StepCounter = 0;
	ControlCommandsExecuted = 0;   // a control command that resets counts for the run it created (incremented after the reset)
	ClearScheduledCommands(TEXT("run start"));   // a new run restarts the logical clock, so an "at=" from the old one must not fire
	CaptionText.Reset();   // a new run starts with no scenario title on screen
	CaptionRaisedWall = 0.0;
	KillEvents.Reset();    // and with no kill feed, no plume and no lab lines from the run before it
	LabLines.Reset();
	InitialLumenTarget = Settings.InitialLumen;
	InitialTectonTarget = Settings.InitialTecton;
	// Predator study: private streams, seeded here but drawn from only while their switch is on.
	CullRng.Initialize(Settings.Seed * 7919 + 1013);
	NullBitRng.Initialize(Settings.Seed * 7919 + 2027);
	CullClock = 0.f;
	NextCullAt = -1.f;
	CullDebt = 0;
	DeathsCull = 0;
	DeathsThirst = 0;
	NextLeviathanIndex = 0;
	StudyLogTimer = 0.f;

	RunId = FString::Printf(TEXT("%s_seed%d_%s"), *FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S")), Settings.Seed, SWModeName(Settings.Mode));
	if (Settings.bWriteLogs)
	{
		Logger.Open(RunId, Settings.Seed, Settings.Mode);
		if (Settings.bStudyLogs)
		{
			Study.Open(Logger.GetDirectory(), RunId, Settings.Seed, Settings.Mode);
			Study.WriteSettings(Settings, GetNumContexts(), GetBanditActionMask());
		}
	}

	TraceX.Init(Settings.TraceCells, Settings.WorldHalfSize, SWArenaHalfY(Settings), Settings.TraceXHalfLife, Settings.TraceMax);
	TraceY.Init(Settings.TraceCells, Settings.WorldHalfSize, SWArenaHalfY(Settings), Settings.TraceYHalfLife, Settings.TraceMax);

	if (PolicyClient.HasServers())
	{
		PolicyClient.Tick();                     // first connection attempt (bounded by the timeout)
		PolicyClient.SetHello(BuildHelloLine()); // sent now to connected servers, and again on every (re)connect
	}

	PopHistory.Reset();
	SpawnPatches();
	SpawnFounders();
	SpawnLeviathans();
	RecomputeStats();
	if (bAutoSelect) CycleSelection();

	UE_LOG(LogSymbioticWorld, Log, TEXT("Run started: %s  mode=%s seed=%d lumen=%d tecton=%d"),
		*RunId, SWModeName(Settings.Mode), Settings.Seed, Settings.InitialLumen, Settings.InitialTecton);
}

void ASWWorldManager::ResetRun()
{
	StartRun();
}

void ASWWorldManager::CycleMode()
{
	ESWLearningMode Next = ESWLearningMode::LearningOff;
	switch (Settings.Mode)
	{
	case ESWLearningMode::LearningOff:       Next = ESWLearningMode::LearningOn; break;
	case ESWLearningMode::LearningOn:        Next = ESWLearningMode::LearningEvolution; break;
	case ESWLearningMode::LearningEvolution: Next = ESWLearningMode::NeutralControl; break;
	default:                                 Next = ESWLearningMode::LearningOff; break;
	}
	SetMode(Next);
}

void ASWWorldManager::SetMode(ESWLearningMode NewMode)
{
	Settings.Mode = NewMode;
	ResetRun();
}

void ASWWorldManager::ToggleDrought()
{
	bDrought = !bDrought;
	UE_LOG(LogSymbioticWorld, Log, TEXT("Drought %s at sim_time %.1f"), bDrought ? TEXT("ON") : TEXT("OFF"), SimTime);
}

void ASWWorldManager::ClearWorld()
{
	Study.Close();
	Logger.Close();
	SelectedAgent = nullptr;
	for (ASWAgent* A : Agents) if (IsValid(A)) A->Destroy();
	for (ASWAgent* A : PendingSpawns) if (IsValid(A)) A->Destroy();
	for (ASWResourcePatch* P : Patches) if (IsValid(P)) P->Destroy();
	for (ASWLeviathan* Lv : Leviathans) if (IsValid(Lv)) Lv->Destroy();
	DestroyScientistAvatars();
	for (TActorIterator<ASWKillMark> It(GetWorld()); It; ++It) It->Destroy();   // visual markers of the old run
	PolicyClient.ClearScientistPings();
	ScientistLastPingSim = -1.f;
	Agents.Reset();
	PendingSpawns.Reset();
	Patches.Reset();
	Leviathans.Reset();
}

void ASWWorldManager::SpawnLeviathans()
{
	UWorld* World = GetWorld();
	if (!World || !Settings.bLeviathan) return;

	FActorSpawnParameters SP;
	SP.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	for (int32 i = 0; i < Settings.LeviathanCount; ++i)
	{
		ASWLeviathan* Lv = World->SpawnActor<ASWLeviathan>(ASWLeviathan::StaticClass(), FTransform::Identity, SP);
		if (!Lv) continue;
		// Init() places the animal on the channel; it draws only from its own visual
		// stream, so adding or removing leviathans does not shift the simulation RNG.
		Lv->Init(this, i);
		if (Settings.bLeviathanEnergy) Lv->SetEnergy(Settings.LeviathanStartEnergy);   // hungry predator (predator study)
		Leviathans.Add(Lv);
	}
	NextLeviathanIndex = Settings.LeviathanCount;
	if (Leviathans.Num() > 0)
	{
		UE_LOG(LogSymbioticWorld, Log, TEXT("Leviathan: %d patrolling the channel (strike radius %.0f uu, cooldown %.1f s)"),
			Leviathans.Num(), Settings.LeviathanStrikeRadius, Settings.LeviathanStrikeCooldown);
	}
}

void ASWWorldManager::LeviathanStep(float Dt)
{
	// Every leviathan moves and nominates its victims first; the reaping happens
	// here, in one place, so death accounting matches the starvation/age path and
	// two animals cannot both claim the same organism.
	TArray<ASWAgent*> Victims;
	TArray<int32> KillerOf;   // predator study: which animal took each victim (logging only)
	for (int32 Li = 0; Li < Leviathans.Num(); ++Li)
	{
		ASWLeviathan* Lv = Leviathans[Li];
		const int32 Before = Victims.Num();
		if (IsValid(Lv)) Lv->Step(Dt, Victims);
		for (int32 k = Before; k < Victims.Num(); ++k) KillerOf.Add(Li);
	}
	TArray<int32> KillsBy;
	KillsBy.Init(0, Leviathans.Num());
	for (int32 k = 0; k < Victims.Num(); ++k)
	{
		// deaths.csv already carries a 'cause' column, so this needs no schema change.
		const int32 Killer = KillerOf.IsValidIndex(k) ? KillerOf[k] : -1;
		const int32 Before = Deaths;
		ReapAgent(Victims[k], TEXT("predation"), Killer, /*bPredation*/ true);
		if (Deaths > Before && KillsBy.IsValidIndex(Killer)) KillsBy[Killer]++;
	}
	if (Settings.bLeviathanEnergy)
	{
		LeviathanLifecycle(Dt, KillsBy);
	}
}

void ASWWorldManager::LeviathanLifecycle(float Dt, const TArray<int32>& KillsBy)
{
	// Hungry predator (docs/PREDATOR_STUDY.md). Energy in from kills, out by burning; breed at the top,
	// starve at the bottom. Births and deaths are applied after every animal is updated, in index order,
	// and nothing here draws from any stream, so the run stays reproducible.
	const float MaxE = FMath::Max(Settings.LeviathanMaxEnergy, 1.f);
	TArray<int32> Breeders, Starved;
	for (int32 Li = 0; Li < Leviathans.Num(); ++Li)
	{
		ASWLeviathan* Lv = Leviathans[Li];
		if (!IsValid(Lv)) continue;
		float E = Lv->GetEnergy();
		E += Settings.LeviathanKillGain * (KillsBy.IsValidIndex(Li) ? KillsBy[Li] : 0);
		const float Torpor = bDrought ? FMath::Max(Settings.LeviathanDroughtBurnScale, 0.f) : 1.f;   // drought torpor
		E -= (Settings.LeviathanBurn + (Lv->IsHunting() ? Settings.LeviathanChaseBurn : 0.f)) * Torpor * Dt;
		E = FMath::Min(E, MaxE);
		Lv->SetEnergy(E);
		if (E >= MaxE) Breeders.Add(Li);
		else if (E <= 0.f) Starved.Add(Li);
	}
	UWorld* World = GetWorld();
	for (int32 Li : Breeders)
	{
		if (!World || Leviathans.Num() >= FMath::Max(Settings.MaxLeviathans, 1)) break;
		ASWLeviathan* Parent = Leviathans[Li];
		FActorSpawnParameters SP;
		SP.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		ASWLeviathan* Child = World->SpawnActor<ASWLeviathan>(ASWLeviathan::StaticClass(), FTransform::Identity, SP);
		if (!Child) continue;
		const int32 ChildIndex = NextLeviathanIndex++;
		Child->Init(this, ChildIndex);
		// Beside the parent, heading the other way, so the two do not hunt the same stretch.
		Child->PlaceAt(Parent->GetTravelX(), -Parent->GetActorForwardVector().X);
		Parent->SetEnergy(0.5f * MaxE);
		Child->SetEnergy(0.5f * MaxE);
		Leviathans.Add(Child);
		Study.LogLeviathanEvent(SimTime, ChildIndex, TEXT("birth"), Parent->GetIndex(), Leviathans.Num());
		UE_LOG(LogSymbioticWorld, Log, TEXT("Leviathan %d bred (child %d) at t=%.1f: %d in the river"), Parent->GetIndex(), ChildIndex, SimTime, Leviathans.Num());
	}
	// Starvation, highest index first so the remaining indices stay valid; the last MinLeviathans survive at 0
	// (MinLeviathans 0: the predator can go extinct).
	for (int32 k = Starved.Num() - 1; k >= 0; --k)
	{
		if (Leviathans.Num() <= FMath::Max(Settings.MinLeviathans, 0)) { Leviathans[Starved[k]]->SetEnergy(0.f); continue; }
		ASWLeviathan* Lv = Leviathans[Starved[k]];
		Study.LogLeviathanEvent(SimTime, Lv->GetIndex(), TEXT("starved"), -1, Leviathans.Num() - 1);
		UE_LOG(LogSymbioticWorld, Log, TEXT("Leviathan %d starved at t=%.1f"), Lv->GetIndex(), SimTime);
		Lv->Destroy();
		Leviathans.RemoveAt(Starved[k]);
	}
}

bool ASWWorldManager::IsSheltered(const FVector& Loc) const
{
	if (!Settings.bTectonFords || !Settings.bTraceFields) return false;
	// Strongest Trace Y at the spot and at 8 points on each of two rings (FordRadius / 2 and FordRadius).
	float Best = TraceY.Sample(Loc.X, Loc.Y);
	for (int32 Ring = 1; Ring <= 2; ++Ring)
	{
		const float R = Settings.FordRadius * 0.5f * Ring;
		for (int32 k = 0; k < 8; ++k)
		{
			const float Ang = k * (PI / 4.f);
			Best = FMath::Max(Best, TraceY.Sample(Loc.X + R * FMath::Cos(Ang), Loc.Y + R * FMath::Sin(Ang)));
			if (Best >= Settings.FordCoverMin) return true;
		}
	}
	return Best >= Settings.FordCoverMin;
}

void ASWWorldManager::ReapAgent(ASWAgent* V, const TCHAR* Cause, int32 Killer, bool bPredation)
{
	if (!IsValid(V)) return;
	const int32 Idx = Agents.Find(V);
	if (Idx == INDEX_NONE) return;
	Deaths++;
	if (bPredation)
	{
		DeathsPredation++;
		DeathsPredationBySpecies[static_cast<int32>(V->GetSpecies())]++;
	}
	else
	{
		DeathsCull++;
	}
	Logger.LogDeath(SimTime, *V, Cause);
	if (Study.IsOpen())
	{
		// Observation only: the victim is still in Agents, standing where it died.
		TArray<const ASWAgent*> InWater;
		CollectInWater(InWater);
		int32 HuntedEligible = 0;
		for (const ASWAgent* W : InWater)
		{
			if (!IsInHuntedWater(W->GetActorLocation())) continue;
			if (Settings.LeviathanTarget == ESWLeviathanTarget::Lumen  && W->GetSpecies() != ESWSpecies::Lumen)  continue;
			if (Settings.LeviathanTarget == ESWLeviathanTarget::Tecton && W->GetSpecies() != ESWSpecies::Tecton) continue;
			HuntedEligible++;
		}
		Study.LogKill(SimTime, *V, Cause, Killer, IsInHuntedWater(V->GetActorLocation()), ComputeGroup(V, InWater),
			NearestLeviathanDist(V->GetActorLocation()), InWater.Num(), HuntedEligible, IsSheltered(V->GetActorLocation()));
		Study.LogLifetime(SimTime, *V, Cause);
	}
	if (bPredation && Look.bPredationEffects)
	{
		// Visual bookkeeping only: the marker actor is spawned from Tick (SpawnPendingKillMarks),
		// never from inside this substep, and nothing here draws from the seeded stream.
		FSWKillEvent K;
		K.Location = V->GetActorLocation();
		K.Rotation = V->GetActorRotation();
		K.Species = V->GetSpecies();
		K.Label = V->GetLabel();
		K.AgentId = V->GetAgentId();
		K.MeshScale = V->GetParams().MeshScale;
		K.SimTime = SimTime;
		K.WallTime = FPlatformTime::Seconds();
		KillEvents.Add(K);
		while (KillEvents.Num() > 8) KillEvents.RemoveAt(0);   // the HUD shows 3; the rest is headroom for a fast run
	}
	const bool bWasSelected = (SelectedAgent == V);
	if (bWasSelected) SelectedAgent = nullptr;
	V->Destroy();
	Agents.RemoveAtSwap(Idx);
	if (bWasSelected && bAutoSelect && Agents.Num() > 0)
	{
		// Deliberately NOT CycleSelection(): that draws from the seeded simulation
		// stream, so a predation event would shift the RNG and make -SWAutoSelect=1
		// (a screenshot-only flag) change the run. Lowest living id is deterministic.
		ASWAgent* Next = nullptr;
		for (ASWAgent* A : Agents)
		{
			if (!IsValid(A)) continue;
			if (!Next || A->GetAgentId() < Next->GetAgentId()) Next = A;
		}
		if (Next) SelectAgent(Next);
	}
}

void ASWWorldManager::CullStep(float Dt)
{
	// Mortality-matched control (docs/PREDATOR_STUDY.md, H2). A Poisson process on its own clock and
	// its own stream: the culler never draws from Rng, and while it is Off this function is not called.
	if (Settings.bCullPauseInDrought && bDrought) return;   // like the Leviathan: one perturbation at a time
	const float Rate = FMath::Max(Settings.CullRatePerMin, 0.f) / 60.f;   // per logical s
	if (Rate <= 0.f) return;
	CullClock += Dt;
	auto NextGap = [&]() { return -FMath::Loge(FMath::Max(1.f - CullRng.FRand(), 1e-7f)) / Rate; };
	if (NextCullAt < 0.f) NextCullAt = CullClock + NextGap();
	while (CullClock >= NextCullAt)
	{
		CullDebt++;
		NextCullAt += NextGap();
	}
	const bool bWater = Settings.CullMode == ESWCullMode::Water;
	const TCHAR* Cause = bWater ? TEXT("cull_water") : TEXT("cull_anywhere");
	while (CullDebt > 0)
	{
		TArray<ASWAgent*> Eligible;
		for (ASWAgent* A : Agents)
		{
			if (!IsValid(A) || !A->IsAlive()) continue;
			if (Settings.CullTarget == ESWLeviathanTarget::Lumen  && A->GetSpecies() != ESWSpecies::Lumen)  continue;
			if (Settings.CullTarget == ESWLeviathanTarget::Tecton && A->GetSpecies() != ESWSpecies::Tecton) continue;
			if (bWater && !IsInHuntedWater(A->GetActorLocation())) continue;
			Eligible.Add(A);
		}
		if (Eligible.Num() == 0)
		{
			if (!Settings.bCullCarryOver) CullDebt = 0;   // without carry-over a kill that finds nobody is lost
			break;
		}
		ReapAgent(Eligible[CullRng.RandRange(0, Eligible.Num() - 1)], Cause, -1, /*bPredation*/ false);
		CullDebt--;
	}
}

int32 ASWWorldManager::GetNumContexts() const
{
	const int32 Level = FMath::Clamp(Settings.PerceptionLevel, 0, 2);
	return Level == 0 ? SW_NUM_ENERGY_BINS : (Level == 1 ? 2 * SW_NUM_ENERGY_BINS : SW_MAX_CONTEXTS);
}

int32 ASWWorldManager::ComputeContext(FSWPercept& P)
{
	const int32 Level = FMath::Clamp(Settings.PerceptionLevel, 0, 2);
	const int32 Bin = P.EnergyBin();
	P.bDangerPerceived = false;
	if (Level == 0) return Bin;   // the default: the energy bin, exactly as before
	const int32 Wet = P.bOnLand ? 0 : 1;
	int32 Danger = 0;
	if (Level >= 2)
	{
		// The null-bit control keeps the table size and removes the information.
		Danger = Settings.bDangerNullBit ? (NullBitRng.FRand() < Settings.DangerNullBitP ? 1 : 0) : (P.bDangerTrue ? 1 : 0);
		P.bDangerPerceived = Danger != 0;
	}
	return Bin + SW_NUM_ENERGY_BINS * Wet + 2 * SW_NUM_ENERGY_BINS * Danger;
}

bool ASWWorldManager::IsInHuntedWater(const FVector& Loc) const
{
	// The strike's water test (ASWLeviathan::IsInWater) and the hunt's channel band (ASWLeviathan::Step).
	if (SWProc::TerrainHeight(Look, Loc.X, Loc.Y) > Look.WaterLevel + Settings.LeviathanWaterMargin) return false;
	return FMath::Abs(Loc.Y - SWProc::RiverCenterY(Look, Loc.X)) <= 2.5f * Look.RiverWidth;
}

float ASWWorldManager::NearestLeviathanDist(const FVector& Loc, FVector* OutAway) const
{
	float Best = TNumericLimits<float>::Max();
	if (OutAway) *OutAway = FVector::ZeroVector;
	for (const ASWLeviathan* Lv : Leviathans)
	{
		if (!IsValid(Lv)) continue;
		FVector D = Loc - Lv->GetActorLocation();
		D.Z = 0.f;
		const float Dist = D.Size();
		if (Dist < Best)
		{
			Best = Dist;
			if (OutAway) *OutAway = D.GetSafeNormal();
		}
	}
	return Best;
}

void ASWWorldManager::CollectInWater(TArray<const ASWAgent*>& Out) const
{
	Out.Reset();
	for (const ASWAgent* A : Agents)
	{
		if (!IsValid(A) || !A->IsAlive()) continue;
		const FVector L = A->GetActorLocation();
		if (SWProc::TerrainHeight(Look, L.X, L.Y) <= Look.WaterLevel) Out.Add(A);   // FSWPercept::bOnLand == false
	}
}

FSWGroupInfo ASWWorldManager::ComputeGroup(const ASWAgent* A, const TArray<const ASWAgent*>& InWater) const
{
	FSWGroupInfo G;
	const FVector Me = A->GetActorLocation();
	const float R2 = FMath::Square(FMath::Max(Settings.StudyGroupRadius, 1.f));
	TArray<FVector, TInlineAllocator<32>> Members;
	Members.Add(Me);
	for (const ASWAgent* W : InWater)
	{
		if (W == A) continue;
		if (FVector::DistSquared2D(Me, W->GetActorLocation()) <= R2) Members.Add(W->GetActorLocation());
	}
	G.GroupSize = Members.Num();
	FVector C = FVector::ZeroVector;
	for (const FVector& M : Members) C += M;
	C /= static_cast<float>(Members.Num());
	G.DistToCentroid = FVector::Dist2D(Me, C);
	float Sum = 0.f;
	int32 Closer = 0;
	for (int32 i = 0; i < Members.Num(); ++i)
	{
		const float D = FVector::Dist2D(Members[i], C);
		Sum += D;
		if (i > 0 && D < G.DistToCentroid) Closer++;
	}
	G.MeanMemberDist = Sum / Members.Num();
	G.PeripheryRank = Members.Num() > 1 ? float(Closer) / float(Members.Num() - 1) : 0.f;
	return G;
}

void ASWWorldManager::StudyLogTick(float Dt)
{
	if (!Study.IsOpen()) return;
	StudyLogTimer += Dt;
	if (StudyLogTimer < FMath::Max(Settings.StudyLogInterval, Settings.LogicalSubstep)) return;
	StudyLogTimer = 0.f;

	TArray<const ASWAgent*> InWater;
	CollectInWater(InWater);
	for (const ASWAgent* A : InWater)
	{
		const float Near = NearestLeviathanDist(A->GetActorLocation());
		Study.LogExposure(SimTime, *A, IsInHuntedWater(A->GetActorLocation()), ComputeGroup(A, InWater), Near, Near <= Settings.DangerRadius,
			IsSheltered(A->GetActorLocation()));
	}

	FSWChannelRow R;
	R.bDrought = bDrought;
	int32 Living = 0, DangerTrue = 0, DangerPerceived = 0, Fleeing = 0;
	double SumSocial[2] = { 0.0, 0.0 }, SumLambda = 0.0, SumHydration = 0.0;
	double SumFlee[SW_NUM_PERCEPT_BLOCKS] = { 0.0, 0.0, 0.0, 0.0 }, SumForage[SW_NUM_PERCEPT_BLOCKS] = { 0.0, 0.0, 0.0, 0.0 };
	for (const ASWAgent* A : Agents)
	{
		if (!IsValid(A) || !A->IsAlive()) continue;
		const int32 Si = static_cast<int32>(A->GetSpecies());
		const FVector L = A->GetActorLocation();
		const FSWGenome& G = A->GetGenome();
		Living++;
		R.N[Si]++;
		if (A->IsInWater()) R.InWater[Si]++;
		SumHydration += A->GetHydration();
		if (IsInHuntedWater(L))
		{
			R.InHunted[Si]++;
			if (IsSheltered(L)) R.ShelteredInHunted++;
			const bool bTarget = Settings.LeviathanTarget == ESWLeviathanTarget::Both
				|| (Settings.LeviathanTarget == ESWLeviathanTarget::Lumen && Si == 0)
				|| (Settings.LeviathanTarget == ESWLeviathanTarget::Tecton && Si == 1);
			if (bTarget)
			{
				R.HuntedEligible++;
				for (const ASWLeviathan* Lv : Leviathans)
				{
					if (IsValid(Lv) && FVector::DistSquared2D(L, Lv->GetActorLocation()) < FMath::Square(Settings.LeviathanSenseRadius)) R.InSense++;
				}
			}
		}
		if (NearestLeviathanDist(L) <= Settings.DangerRadius) DangerTrue++;
		if (A->GetPercept().bDangerPerceived) DangerPerceived++;
		if (A->GetCurrentAction() == ESWAction::Flee) Fleeing++;
		SumSocial[Si] += G.Social;
		SumLambda += G.Lambda;
		for (int32 B = 0; B < SW_NUM_PERCEPT_BLOCKS; ++B)
		{
			SumFlee[B] += G.InnatePrior[B][static_cast<int32>(ESWAction::Flee)];
			SumForage[B] += G.InnatePrior[B][static_cast<int32>(ESWAction::Forage)];
		}
	}
	for (const ASWLeviathan* Lv : Leviathans)
	{
		if (!IsValid(Lv)) continue;
		const bool bReady = Lv->GetStrikeTimer() <= 0.f && !(Settings.bLeviathanPauseInDrought && bDrought);
		if (bReady) R.LeviathansReady++;
		R.NLeviathans++;
		R.MeanLeviathanEnergy += Lv->GetEnergy();
		Study.LogLeviathan(SimTime, Lv->GetIndex(), Lv->GetActorLocation(), Lv->IsHunting(), bReady, Lv->GetKills(), Lv->GetEnergy());
	}
	R.KillsPredation = DeathsPredation;
	R.KillsCull = DeathsCull;
	R.DeathsThirst = DeathsThirst;
	if (R.NLeviathans > 0) R.MeanLeviathanEnergy /= R.NLeviathans;
	if (Living > 0) R.MeanHydration = float(SumHydration / Living);
	if (Living > 0)
	{
		R.DangerTrueFrac = float(DangerTrue) / Living;
		R.DangerPerceivedFrac = float(DangerPerceived) / Living;
		R.FleeShare = float(Fleeing) / Living;
		R.MeanLambda = float(SumLambda / Living);
		for (int32 B = 0; B < SW_NUM_PERCEPT_BLOCKS; ++B)
		{
			R.MeanPriorFlee[B] = float(SumFlee[B] / Living);
			R.MeanPriorForage[B] = float(SumForage[B] / Living);
		}
	}
	for (int32 i = 0; i < 2; ++i) R.MeanSocial[i] = R.N[i] > 0 ? float(SumSocial[i] / R.N[i]) : 0.f;
	Study.LogChannel(SimTime, R);
}

FVector ASWWorldManager::RandomArenaPoint(float Margin)
{
	const float HX = FMath::Max(Settings.WorldHalfSize - Margin, 100.f);
	const float HY = FMath::Max(SWArenaHalfY(Settings) - Margin, 100.f);
	FVector P(Rng.FRandRange(-HX, HX), Rng.FRandRange(-HY, HY), 0.f);
	P.Z = SWProc::GroundZ(Look, P.X, P.Y);
	return P;
}

void ASWWorldManager::SpawnPatches()
{
	UWorld* World = GetWorld();
	if (!World) return;

	FActorSpawnParameters SP;
	SP.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	auto SpawnType = [&](int32 Type, int32 Count)
	{
		for (int32 i = 0; i < Count; ++i)
		{
			// Best of a few seeded draws: out of every channel (main and tributaries), and at least
			// PatchMinSpacing from the patches already placed, so the herds spread over the whole valley
			// floor instead of stacking on one bank. Falls back to the most isolated draw.
			// Fallback = the driest, farthest-from-water draw seen, so a patch never lands in a channel
			// even when every draw fails the spacing test.
			FVector Loc = FVector::ZeroVector;
			float BestScore = -1.f, FallbackRank = -1.f;
			for (int32 Try = 0; Try < 24 && BestScore < Settings.PatchMinSpacing; ++Try)
			{
				const FVector Candidate = RandomArenaPoint(300.f);
				float ChannelWidth = 1.f, ChannelDepth = 0.f;
				// Two statements on purpose: RiverDistance writes ChannelWidth, and in one expression the
				// order of the call and the divisor's read is unspecified (MSVC read the initial 1.f in a
				// non-unity build and the written width in a unity build, 2026-09-14).
				const float RiverDist = SWProc::RiverDistance(Look, Candidate.X, Candidate.Y, ChannelWidth, ChannelDepth);
				const float Ratio = RiverDist / FMath::Max(ChannelWidth, 1.f);
				const bool bDry = SWProc::TerrainHeight(Look, Candidate.X, Candidate.Y) >= Look.WaterLevel + Settings.PatchDryMargin;   // the floor noise puts puddles past the channel test
				const float Rank = Ratio + (bDry ? 100.f : 0.f);
				if (Rank > FallbackRank) { FallbackRank = Rank; if (BestScore < 0.f) Loc = Candidate; }
				if (Ratio < Settings.PatchChannelClearance || !bDry) continue;
				float Nearest = TNumericLimits<float>::Max();
				for (const ASWResourcePatch* Other : Patches) if (IsValid(Other)) Nearest = FMath::Min(Nearest, FVector::Dist2D(Other->GetActorLocation(), Candidate));
				const float Score = FMath::Min(Nearest, Settings.PatchMinSpacing);
				if (Score > BestScore) { BestScore = Score; Loc = Candidate; }
			}
			Loc.Z = SWProc::TerrainHeight(Look, Loc.X, Loc.Y);
			ASWResourcePatch* P = World->SpawnActor<ASWResourcePatch>(ASWResourcePatch::StaticClass(), Loc, FRotator::ZeroRotator, SP);
			if (!P) continue;
			// Regen varies per patch so the landscape is not uniform.
			const float Regen = Settings.PatchRegenPerSec * Rng.FRandRange(0.6f, 1.4f);
			P->Init(Type, Settings.PatchCapacity, Regen, Rng.FRandRange(0.5f, 1.0f));
			P->SetBankSide(SWProc::BankSide(Look, Loc.X, Loc.Y));
			Patches.Add(P);
		}
	};
	SpawnType(0, Settings.ResourcePatchesA);
	SpawnType(1, Settings.ResourcePatchesB);

	// Where the food is, per bank of the main channel: the bank cycle moves regrowth between these two sets.
	int32 OnPos[2] = { 0, 0 }, OnNeg[2] = { 0, 0 };
	for (const ASWResourcePatch* P : Patches)
	{
		if (!IsValid(P)) continue;
		(P->GetBankSide() > 0 ? OnPos : OnNeg)[FMath::Clamp(P->GetResourceType(), 0, 1)]++;
	}
	// Shutdown order for BankCycleRamp: within each (type, bank) set, farthest from the centreline first, nearest
	// last. Distances are seeded positions, ties broken by spawn index: no draw.
	for (int32 Type = 0; Type < 2; ++Type)
	{
		for (int32 Side = -1; Side <= 1; Side += 2)
		{
			TArray<TPair<float, int32>> Order;
			for (int32 i = 0; i < Patches.Num(); ++i)
			{
				const ASWResourcePatch* P = Patches[i];
				if (!IsValid(P) || P->GetResourceType() != Type || P->GetBankSide() != Side) continue;
				const FVector PL = P->GetActorLocation();
				Order.Emplace(FMath::Abs(PL.Y - SWProc::RiverCenterY(Look, PL.X)), i);
			}
			Order.Sort([](const TPair<float, int32>& A, const TPair<float, int32>& B) { return A.Key != B.Key ? A.Key > B.Key : A.Value < B.Value; });
			for (int32 k = 0; k < Order.Num(); ++k)
			{
				Patches[Order[k].Value]->SetOffOrder(Order.Num() > 1 ? float(k) / float(Order.Num() - 1) : 0.f);
			}
		}
	}
	UE_LOG(LogSymbioticWorld, Log, TEXT("Patches: A %d on +Y / %d on -Y, B %d on +Y / %d on -Y (bank cycle %s)"),
		OnPos[0], OnNeg[0], OnPos[1], OnNeg[1], Settings.bBankCycle ? TEXT("on") : TEXT("off"));
	if (Settings.bBankCycle)
	{
		// Precondition for a migration rather than a famine: every patch the cycle can switch off needs a patch of
		// the same type on the other bank inside the eating species' SenseRange.
		for (int32 Type = 0; Type < 2; ++Type)
		{
			const bool bAffected = Settings.BankCycleScope == ESWBankCycleScope::Both
				|| (Type == 0 && Settings.BankCycleScope == ESWBankCycleScope::ResourceA)
				|| (Type == 1 && Settings.BankCycleScope == ESWBankCycleScope::ResourceB);
			if (!bAffected) continue;
			const float Sense = Type == 0 ? LumenParams.SenseRange : TectonParams.SenseRange;
			int32 Total = 0, Seen = 0;
			for (const ASWResourcePatch* P : Patches)
			{
				if (!IsValid(P) || P->GetResourceType() != Type) continue;
				float Nearest = -1.f;
				for (const ASWResourcePatch* Q : Patches)
				{
					if (!IsValid(Q) || Q->GetResourceType() != Type || Q->GetBankSide() == P->GetBankSide()) continue;
					const float D = FVector::Dist2D(P->GetActorLocation(), Q->GetActorLocation());
					if (Nearest < 0.f || D < Nearest) Nearest = D;
				}
				Total++;
				if (Nearest >= 0.f && Nearest <= Sense) Seen++;
			}
			UE_LOG(LogSymbioticWorld, Log, TEXT("Bank cycle: %d/%d type-%d patches see a far-bank patch of their type within SenseRange %.0f"),
				Seen, Total, Type, Sense);
		}
		// A patch switches off OffOrder x BankCycleRamp s into the phase; the one nearest the river has OffOrder 1,
		// so with Ramp >= Period it never switches off and keeps the home bank feeding the whole phase.
		if (Settings.BankCycleRamp >= Settings.BankCyclePeriod)
		{
			UE_LOG(LogSymbioticWorld, Warning, TEXT("Bank cycle: BankCycleRamp %.0f s >= BankCyclePeriod %.0f s - the patches nearest the river never switch off"),
				Settings.BankCycleRamp, Settings.BankCyclePeriod);
		}
	}
}

FSWGenome ASWWorldManager::MakeFounderGenome()
{
	FSWGenome G = Settings.FounderGenome;
	if (Settings.Mode == ESWLearningMode::LearningOn)
	{
		// Mode B: identical learning parameters for everyone; nothing to evolve.
		G.Clamp();
		return G;
	}
	// Modes A / C / N: founders vary so selection (or drift) has standing variation.
	G = G.Mutated(Rng, Settings.FounderSpread);
	// Predator study: standing variation in the active inheritance arm's extra genes (drawn only when on).
	if (Settings.InheritanceMode != ESWInheritanceMode::None)
	{
		G.MutateExtras(Rng, Settings.InheritanceMode, Settings.FounderSpread, Settings.FounderSpread, GetNumPerceptBlocks(), GetBanditActionMask());
	}
	return G;
}

FSWGenome ASWWorldManager::MakeChildGenome(const FSWGenome& Parent)
{
	if (Settings.Mode == ESWLearningMode::LearningOn)
	{
		return Parent;   // exact copy: meta-parameters fixed
	}
	FSWGenome G = Parent.Mutated(Rng, Settings.MutationSigma);
	if (Settings.InheritanceMode != ESWInheritanceMode::None)
	{
		G.MutateExtras(Rng, Settings.InheritanceMode, Settings.LambdaSigma, Settings.InnatePriorSigma, GetNumPerceptBlocks(), GetBanditActionMask());
	}
	return G;
}

void ASWWorldManager::SpawnFounders()
{
	const float AgeSpread = FMath::Clamp(Settings.FounderAgeSpread, 0.f, 0.95f);
	for (int32 i = 0; i < Settings.InitialLumen; ++i)
	{
		ASWAgent* A = SpawnAgent(ESWSpecies::Lumen, MakeFounderGenome(), RandomArenaPoint(200.f), -1, 0, LumenParams.StartEnergy);
		if (!A) continue;
		A->SetAge(Rng.FRandRange(0.f, AgeSpread * LumenParams.MaxAge));
		Agents.Add(A);
	}
	for (int32 i = 0; i < Settings.InitialTecton; ++i)
	{
		ASWAgent* A = SpawnAgent(ESWSpecies::Tecton, MakeFounderGenome(), RandomArenaPoint(200.f), -1, 0, TectonParams.StartEnergy);
		if (!A) continue;
		A->SetAge(Rng.FRandRange(0.f, AgeSpread * TectonParams.MaxAge));
		Agents.Add(A);
	}
}

ASWAgent* ASWWorldManager::SpawnAgent(ESWSpecies Species, const FSWGenome& Genome, const FVector& Loc, int32 ParentId, int32 Generation, float Energy,
                                      const ASWAgent* Parent)
{
	UWorld* World = GetWorld();
	if (!World) return nullptr;
	FActorSpawnParameters SP;
	SP.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	ASWAgent* A = World->SpawnActor<ASWAgent>(ASWAgent::StaticClass(), Loc, FRotator::ZeroRotator, SP);
	if (!A) return nullptr;
	const FSWSpeciesParams& P = Species == ESWSpecies::Lumen ? LumenParams : TectonParams;
	A->Init(this, Species, P, Genome, NextAgentId++, ParentId, Generation, Energy, Parent);
	AssignPolicy(A);
	return A;
}

bool ASWWorldManager::TryReproduce(ASWAgent* Parent)
{
	if (!Parent || !Parent->IsAlive()) return false;
	if (Agents.Num() + PendingSpawns.Num() >= Settings.MaxPopulation) return false;

	const FSWSpeciesParams& P = Parent->GetParams();
	if (Parent->GetEnergy() < P.ReproThreshold) return false;
	if (AtSpeciesCap(Parent->GetSpecies())) return false;

	// Parent pays the cost; child is born with it. Selection pressure comes from
	// this cost plus the energy threshold, nothing else.
	const FSWGenome ChildGenome = MakeChildGenome(Parent->GetGenome());
	const FVector Offset = FVector(Rng.FRandRange(-120.f, 120.f), Rng.FRandRange(-120.f, 120.f), 0.f);
	FVector Loc = Parent->GetActorLocation() + Offset;
	ClampToArena(Loc);
	Loc.Z = GetGroundZ(Loc.X, Loc.Y);

	ASWAgent* Child = SpawnAgent(Parent->GetSpecies(), ChildGenome, Loc, Parent->GetAgentId(), Parent->GetGeneration() + 1, P.ReproCost, Parent);
	if (!Child) return false;

	Parent->PayEnergy(P.ReproCost);

	PendingSpawns.Add(Child);
	Births++;
	Logger.LogBirth(SimTime, *Parent, *Child);
	return true;
}

// ---------------------------------------------------------------------------
// Per-frame driver and fixed logical step
// ---------------------------------------------------------------------------

void ASWWorldManager::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	// Server list file: wall-clock poll, applied here, between frames, so never between an organism's
	// PrepareDecision() and ResolveDecision() (both happen inside one substep) and never inside the
	// fixed-step loop below. Without any server this is a timestamp check every PolicyFilePollSec.
	PollPolicyFile(false);
	// Live control file: same placement and the same rules (wall clock, between frames, never inside a substep,
	// no seeded draws). Polled while paused too, so "pause=off" works. Without a file this is one stat every
	// ControlFilePollSec; without new lines nothing in the sim changes.
	PollControlFile();
	// Scheduled commands ("at=<sim_time> <command>"): same placement and the same rules as the poll above
	// (between frames, never inside a substep, no seeded draws). Fires on the logical clock, not the wall clock.
	RunDueScheduledCommands();
	if (PolicyClient.HasServers())
	{
		// Live back-off configuration for a server that stops replying (docs/POLICY_API.md). Set here,
		// between frames, so "set Settings.PolicyBackoffMaxSec=30" takes effect without a restart.
		PolicyClient.SetBackoff(Settings.PolicyTimeoutBackoffAfter, Settings.PolicyBackoffStartSec, Settings.PolicyBackoffMaxSec);
		PolicyClient.Tick();
		// Bridge "log" side messages (docs/POLICY_API.md): kept for the SYMBIOTIC LAB panel. Text only,
		// visual layer, nothing reaches an organism.
		TArray<FString> NewLabLines;
		PolicyClient.DrainLogLines(NewLabLines);
		for (const FString& Line : NewLabLines) PushLabLine(Line);
		const double NowWall = FPlatformTime::Seconds();
		if (NowWall >= PolicyReportNextTime)
		{
			PolicyReportNextTime = NowWall + 10.0;
			int32 Bound[2] = { 0, 0 };
			for (const ASWAgent* A : Agents) if (IsValid(A) && A->IsAlive() && A->IsExternal()) Bound[static_cast<int32>(A->GetSpecies())]++;
			UE_LOG(LogSymbioticWorld, Log, TEXT("Policy servers: %d configured, %d connected; bound organisms %d/%d (Lumen %d, Tecton %d); external decisions %d, fallbacks %d"),
				PolicyClient.NumServers(), PolicyClient.NumConnected(), Bound[0] + Bound[1], Agents.Num(), Bound[0], Bound[1],
				ExtDecisions[0] + ExtDecisions[1], ExtFallbacks[0] + ExtFallbacks[1]);
		}
	}
	// Field-team avatars: rendered-frame visual layer, updated while paused too
	// (the labels should face the camera even when time is stopped).
	UpdateScientistAvatars(DeltaSeconds);
	// Predation kill effects: one marker actor per new kill, spawned here, between frames, never
	// inside a substep. The marker animates and destroys itself (ASWKillMark).
	SpawnPendingKillMarks();

	const bool bRunning = !bPaused && TimeScale > 0.f;
	int32 Steps = 0;
	if (bRunning)
	{
		const double T0 = FPlatformTime::Seconds();

		Accumulator += DeltaSeconds * TimeScale;
		const float Dt = FMath::Max(Settings.LogicalSubstep, 0.01f);
		while (Accumulator >= Dt && Steps < Settings.MaxSubstepsPerFrame)
		{
			if (QuitAtSimTime > 0.f && SimTime >= QuitAtSimTime) break;   // exact, frame-rate independent end
			StepWorld(Dt);
			Accumulator -= Dt;
			Steps++;
		}
		// If we hit the substep cap, drop the backlog rather than spiralling.
		if (Steps >= Settings.MaxSubstepsPerFrame) Accumulator = 0.f;

		LastStepMs = static_cast<float>((FPlatformTime::Seconds() - T0) * 1000.0);
	}

	// Visual-only per-frame work, never inside a substep, and also while paused (the interpolation
	// alpha is simply frozen): a paused close-up keeps choosing its LOD, and founders spawned by a
	// reset issued while paused still get a pose. Timed on its own for -SWCreatureAudit.
	const double PoseStart = FPlatformTime::Seconds();
	for (ASWAgent* A : Agents) if (IsValid(A)) A->UpdateAuthoredVisual(Accumulator);
	// Same interpolation for the predator, which is also only moved on the substep.
	for (ASWLeviathan* Lv : Leviathans) if (IsValid(Lv)) Lv->UpdateVisual(Accumulator);
	const double CreaturePoseMs = (FPlatformTime::Seconds() - PoseStart) * 1000.0;
	if (Steps > 0 && Look.bLumenTrails)
	{
		for (ASWAgent* A : Agents) if (IsValid(A)) A->UpdateTrailVisual();
	}

	if (!bRunning) return;

	while (NextScreenshotIdx < ScreenshotTimes.Num() && SimTime >= ScreenshotTimes[NextScreenshotIdx])
	{
		if (FParse::Param(FCommandLine::Get(), TEXT("SWCreatureAudit")))
		{
			float WorstGroundError = 0.f;
			int32 GroundedCount = 0;
			int32 LodCount[4] = { 0, 0, 0, 0 };   // rendered LOD histogram (index 3 = LOD 3+)
			for (const ASWAgent* A : Agents) if (IsValid(A))
			{
				WorstGroundError = FMath::Max(WorstGroundError, A->GetCreatureGroundError());
				if (A->GetCreatureGroundError() < 1.f) ++GroundedCount;
				const int32 Lod = A->GetCreatureLOD();
				if (Lod >= 0) ++LodCount[FMath::Min(Lod, 3)];
			}
			UE_LOG(LogSymbioticWorld, Log, TEXT("Creature visual audit: agents=%d update_ms=%.3f within_1cm=%d max_reach_error_cm=%.2f lod0=%d lod1=%d lod2=%d lod3+=%d"),
				Agents.Num(), CreaturePoseMs, GroundedCount, WorstGroundError, LodCount[0], LodCount[1], LodCount[2], LodCount[3]);
		}
		const FString Name = FString::Printf(TEXT("SW_%s_t%04d.png"), *RunId, FMath::RoundToInt(ScreenshotTimes[NextScreenshotIdx]));
		FScreenshotRequest::RequestScreenshot(Name, /*bShowUI*/ true, /*bAddFilenameSuffix*/ false);
		UE_LOG(LogSymbioticWorld, Log, TEXT("Screenshot requested: %s (sim %.1f)"), *Name, SimTime);
		NextScreenshotIdx++;
	}

	if (QuitAtSimTime > 0.f && SimTime >= QuitAtSimTime && !bQuitRequested)
	{
		bQuitRequested = true;
		Logger.Flush();
		Study.Flush();
		UE_LOG(LogSymbioticWorld, Log, TEXT("SWDuration reached (%.1f s); quitting. Logs: %s"), SimTime, *Logger.GetDirectory());
		if (UWorld* W = GetWorld())
		{
			if (APlayerController* PC = W->GetFirstPlayerController())
			{
				PC->ConsoleCommand(TEXT("quit"));
				return;
			}
		}
		FPlatformMisc::RequestExit(false);
	}
}

void ASWWorldManager::UpdateBankCycle()
{
	// Integer counters advanced once per unpaused substep: phase boundaries are exact at any time scale and the run
	// is reproducible from seed + settings. The phase is ADVANCED, never recomputed from the elapsed total, so a live
	// change of BankCyclePeriod / BankCycleWarmup only lengthens or shortens the current phase (a period already
	// exceeded flips on the next substep), and a live LogicalSubstep change rescales the counters so the cycle keeps
	// its clock in logical seconds. With the settings fixed this gives the same flip steps as the pre-2026-09-18
	// closed form (Elapsed - Warmup) / Period.
	if (!Settings.bBankCycle)
	{
		ActiveBank = 0;
		BankCycleStartStep = -1;
		BankCycleClockSteps = 0;
		BankCyclePhaseStep = 0;
		BankCyclePhaseBank = 0;
		BankCycleLastDt = 0.f;
		return;
	}
	if (BankCycleStartStep < 0)
	{
		BankCycleStartStep = StepCounter;
		BankCycleClockSteps = 0;
		BankCyclePhaseStep = 0;
		BankCyclePhaseBank = 0;
		BankCycleLatchedStart = Settings.BankCycleStartBank >= 0 ? 1 : -1;
	}
	if (Settings.bBankCyclePauseInDrought && bDrought)
	{
		ActiveBank = 0;   // the phase holds and both banks regrow: one pressure at a time
		return;
	}
	const float Dt = FMath::Max(Settings.LogicalSubstep, 0.01f);
	if (BankCycleLastDt > 0.f && Dt != BankCycleLastDt)
	{
		const float Scale = BankCycleLastDt / Dt;
		BankCycleClockSteps = FMath::RoundToInt(BankCycleClockSteps * Scale);
		BankCyclePhaseStep = FMath::RoundToInt(BankCyclePhaseStep * Scale);
	}
	BankCycleLastDt = Dt;
	const int32 PeriodSteps = FMath::Max(1, FMath::RoundToInt(FMath::Clamp(Settings.BankCyclePeriod / Dt, 1.f, 1.e9f)));
	const int32 WarmupSteps = FMath::Max(0, FMath::RoundToInt(FMath::Clamp(Settings.BankCycleWarmup / Dt, 0.f, 1.e9f)));
	const int32 Elapsed = BankCycleClockSteps++;   // this substep's index among the unpaused ones
	if (BankCyclePhaseBank == 0)
	{
		if (Elapsed < WarmupSteps)
		{
			ActiveBank = 0;
			BankCyclePhaseStep = 0;
			return;
		}
		BankCyclePhaseBank = BankCycleLatchedStart;
		BankCyclePhaseStep = 0;
	}
	else if (++BankCyclePhaseStep >= PeriodSteps)
	{
		BankCyclePhaseBank = -BankCyclePhaseBank;
		BankCyclePhaseStep = 0;
	}
	ActiveBank = BankCyclePhaseBank;
}

float ASWWorldManager::GetBankCycleSecondsToSwitch() const
{
	if (!Settings.bBankCycle) return -1.f;
	if (Settings.bBankCyclePauseInDrought && bDrought) return -1.f;
	const float Dt = FMath::Max(Settings.LogicalSubstep, 0.01f);
	const int32 PeriodSteps = FMath::Max(1, FMath::RoundToInt(FMath::Clamp(Settings.BankCyclePeriod / Dt, 1.f, 1.e9f)));
	const int32 WarmupSteps = FMath::Max(0, FMath::RoundToInt(FMath::Clamp(Settings.BankCycleWarmup / Dt, 0.f, 1.e9f)));
	if (BankCycleStartStep < 0) return WarmupSteps * Dt;
	// Counted from the last substep that advanced the clock (its index is BankCycleClockSteps - 1).
	if (BankCyclePhaseBank == 0) return FMath::Max(WarmupSteps - FMath::Max(BankCycleClockSteps - 1, 0), 0) * Dt;
	return FMath::Max(PeriodSteps - BankCyclePhaseStep, 0) * Dt;
}

void ASWWorldManager::StepWorld(float Dt)
{
	SimTime += Dt;
	StepCounter++;

	// 0) Trace fields decay on the logical clock.
	if (Settings.bTraceFields)
	{
		TraceX.Decay(Dt);
		TraceY.Decay(Dt);
	}

	// 1) Resources regrow. Trace Y (Tecton soil work) multiplies regrowth in its cell,
	//    on top of (not instead of) the drought multiplier.
	const float RegenMul = bDrought ? Settings.DroughtRegenMultiplier : 1.f;
	// Floored above 0 so a drought never reaches ASWResourcePatch::Step's zero-capacity branch (that branch is the
	// bank cycle's switched-off bank only); with the floor a drought keeps its 1-unit minimum capacity as before.
	const float CapMul = bDrought ? FMath::Max(Settings.DroughtCapacityMultiplier, KINDA_SMALL_NUMBER) : 1.f;
	ResourceTotalA = ResourceTotalB = 0.f;
	ResourceCapA = ResourceCapB = 0.f;
	// Bank cycle: on the inactive bank the affected types do not regrow at all (the soil term included) and
	// their capacity is scaled down so the stock decays to a residue; on the active bank regrowth is
	// x BankCycleOnRegen. Composes with the drought multipliers.
	UpdateBankCycle();
	const float OffCap = FMath::Clamp(Settings.BankCycleOffCapacity, 0.f, 1.f);
	ResourceAByBank[0] = ResourceAByBank[1] = 0.f;
	for (ASWResourcePatch* P : Patches)
	{
		float LocalMul = RegenMul;
		float LocalCap = CapMul;
		float CycleCapFactor = 1.f;   // the RESOURCES card reads the cycle's effective capacity, never the drought's
		bool bCycleOff = false;
		if (Settings.bTraceFields)
		{
			LocalMul *= 1.f + Settings.TraceYRegenGain * FMath::Clamp(SoilAroundPatch(P->GetActorLocation()), 0.f, 1.f);
		}
		if (ActiveBank != 0)
		{
			const bool bAffected = Settings.BankCycleScope == ESWBankCycleScope::Both
				|| (Settings.BankCycleScope == ESWBankCycleScope::ResourceA && P->GetResourceType() == 0)
				|| (Settings.BankCycleScope == ESWBankCycleScope::ResourceB && P->GetResourceType() == 1);
			if (bAffected)
			{
				if (P->GetBankSide() != ActiveBank)
				{
					// Progressive shutdown: off once the phase has run OffOrder x BankCycleRamp seconds.
					const float RampSteps = FMath::Clamp(Settings.BankCycleRamp / Dt, 0.f, 1.e9f);
					if (float(BankCyclePhaseStep) >= P->GetOffOrder() * RampSteps)
					{
						LocalMul = 0.f; LocalCap *= OffCap; CycleCapFactor = OffCap; bCycleOff = true;
					}
				}
				else { LocalMul *= FMath::Max(Settings.BankCycleOnRegen, 0.f); }
			}
		}
		P->Step(Dt, LocalMul, LocalCap);
		if (bCycleOff && Settings.bBankCycleHardOff) { P->Take(P->GetStock()); }
		if (P->GetResourceType() == 0)
		{
			ResourceTotalA += P->GetStock(); ResourceCapA += P->GetCapacity() * CycleCapFactor;
			ResourceAByBank[P->GetBankSide() > 0 ? 0 : 1] += P->GetStock();
		}
		else { ResourceTotalB += P->GetStock(); ResourceCapB += P->GetCapacity() * CycleCapFactor; }
	}

	// 2) Agents act. Iterate over a stable copy: children go to PendingSpawns.
	for (int32 i = Agents.Num() - 1; i >= 0; --i)
	{
		ASWAgent* A = Agents[i];
		if (!IsValid(A)) { Agents.RemoveAtSwap(i); continue; }
		const bool bAliveBefore = A->IsAlive();
		const int32 CrossingsBefore = A->GetRiverCrossings();
		const bool bAlive = A->Step(Dt);
		// Credited before the death branch below destroys the actor: a crossing completed in the substep an
		// organism dies still counts, and matches the lifetime value deaths.csv records for it.
		RiverCrossings[static_cast<int32>(A->GetSpecies())] += A->GetRiverCrossings() - CrossingsBefore;
		if (bAliveBefore && !bAlive)
		{
			// "thirst" exists only with Settings.bThirst (predator study); otherwise the rule is unchanged.
			const TCHAR* Cause = A->DiedOfThirst() ? TEXT("thirst") : (A->GetEnergy() <= 0.f ? TEXT("starvation") : TEXT("age"));
			if (A->DiedOfThirst()) DeathsThirst++;
			else if (A->GetEnergy() <= 0.f) DeathsStarvation++;
			Deaths++;
			Logger.LogDeath(SimTime, *A, Cause);
			if (Study.IsOpen()) Study.LogLifetime(SimTime, *A, Cause);
			const bool bWasSelected = (SelectedAgent == A);
			if (bWasSelected) SelectedAgent = nullptr;
			A->Destroy();
			Agents.RemoveAtSwap(i);
			if (bWasSelected && bAutoSelect) CycleSelection();
		}
	}

	// 2a) Leviathan: the river predator patrols the channel and strikes organisms
	//     that are in the water. Spatial selection pressure, not a species — see
	//     ASWLeviathan. Runs after the agents have moved this substep so a kill
	//     reflects where the organism actually ended up.
	if (Settings.bLeviathan && Leviathans.Num() > 0)
	{
		LeviathanStep(Dt);
	}

	// 2a') Predator study: the mortality-matched culler (docs/PREDATOR_STUDY.md). Off by default; it
	//      draws only from its own stream, so a run without it is untouched.
	if (Settings.CullMode != ESWCullMode::Off)
	{
		CullStep(Dt);
	}

	// 2b) External policies: organisms assigned to a server prepared their decision in Step()
	//     (percept, context, feasibility mask) and now get the server's action, or the built-in
	//     bandit's if none arrived. Nothing here runs when no server is configured.
	if (PolicyClient.HasServers())
	{
		PolicyExchange();
	}

	// 3) Signals: every agent currently signalling broadcasts its known resource
	//    location to same-species neighbours within its social range.
	for (ASWAgent* A : Agents)
	{
		if (!A->IsSignalling()) continue;
		FSWPercept Pc;
		BuildPercept(A, Pc);
		if (!Pc.bResourceKnown) continue;
		const float Range = A->GetParams().NeighbourRange * (0.5f + A->GetGenome().Social);
		for (ASWAgent* B : Agents)
		{
			if (B == A || B->GetSpecies() != A->GetSpecies()) continue;
			if (FVector::DistSquared2D(A->GetActorLocation(), B->GetActorLocation()) <= Range * Range)
			{
				B->ReceiveSignal(Pc.NearestResourceLoc, SimTime);
			}
		}
	}

	// 4) Admit children.
	if (PendingSpawns.Num() > 0)
	{
		Agents.Append(PendingSpawns);
		PendingSpawns.Reset();
	}

	// 5) Neutral control births (fitness-independent).
	if (Settings.Mode == ESWLearningMode::NeutralControl)
	{
		NeutralBirthStep(Dt);
	}

	// 6) Stats + logging.
	StatsTimer += Dt;
	if (StatsTimer >= 0.5f)
	{
		StatsTimer = 0.f;
		RecomputeStats();
	}
	LogTick(Dt);
	StudyLogTick(Dt);   // no-op unless Settings.bStudyLogs; observation only
}

bool ASWWorldManager::AtSpeciesCap(ESWSpecies S) const
{
	const int32 Cap = S == ESWSpecies::Lumen ? Settings.MaxLumen : Settings.MaxTecton;
	if (Cap <= 0) return false;   // no per-species ceiling: nothing counted, nothing changes
	int32 N = 0;
	for (const ASWAgent* A : Agents) if (IsValid(A) && A->IsAlive() && A->GetSpecies() == S) ++N;
	for (const ASWAgent* A : PendingSpawns) if (IsValid(A) && A->GetSpecies() == S) ++N;
	return N >= Cap;
}

void ASWWorldManager::NeutralBirthStep(float Dt)
{
	NeutralBirthTimer += Dt;
	if (NeutralBirthTimer < Settings.NeutralBirthInterval) return;
	NeutralBirthTimer = 0.f;

	auto BirthFor = [&](ESWSpecies S, int32 Target)
	{
		TArray<ASWAgent*> Candidates;
		for (ASWAgent* A : Agents) if (A->GetSpecies() == S && A->IsAlive()) Candidates.Add(A);
		if (Candidates.Num() == 0 || Candidates.Num() >= Target) return;
		if (Agents.Num() + PendingSpawns.Num() >= Settings.MaxPopulation) return;
		if (AtSpeciesCap(S)) return;
		// Uniformly random parent: reproduction carries no information about fitness.
		ASWAgent* Parent = Candidates[Rng.RandRange(0, Candidates.Num() - 1)];
		const FSWSpeciesParams& P = Parent->GetParams();
		FVector Loc = Parent->GetActorLocation() + FVector(Rng.FRandRange(-120.f, 120.f), Rng.FRandRange(-120.f, 120.f), 0.f);
		ClampToArena(Loc);
		Loc.Z = GetGroundZ(Loc.X, Loc.Y);
		ASWAgent* Child = SpawnAgent(S, MakeChildGenome(Parent->GetGenome()), Loc, Parent->GetAgentId(), Parent->GetGeneration() + 1, P.StartEnergy, Parent);
		if (!Child) return;
		PendingSpawns.Add(Child);
		Births++;
		Logger.LogBirth(SimTime, *Parent, *Child);
	};
	BirthFor(ESWSpecies::Lumen, InitialLumenTarget);
	BirthFor(ESWSpecies::Tecton, InitialTectonTarget);

	if (PendingSpawns.Num() > 0)
	{
		Agents.Append(PendingSpawns);
		PendingSpawns.Reset();
	}
}

// ---------------------------------------------------------------------------
// Perception
// ---------------------------------------------------------------------------

void ASWWorldManager::BuildPercept(const ASWAgent* Agent, FSWPercept& Out) const
{
	Out = FSWPercept();
	if (!Agent) return;

	const FVector Loc = Agent->GetActorLocation();
	const FSWSpeciesParams& P = Agent->GetParams();
	Out.Energy = Agent->GetEnergy();
	Out.MaxEnergy = P.MaxEnergy;

	// Nearest patch of the preferred type within sense range, with stock > 0.
	float BestD2 = P.SenseRange * P.SenseRange;
	for (ASWResourcePatch* Patch : Patches)
	{
		if (Patch->GetResourceType() != P.PreferredResourceType) continue;
		if (Patch->GetStock() <= 0.5f) continue;
		const float D2 = FVector::DistSquared2D(Loc, Patch->GetActorLocation());
		if (D2 < BestD2)
		{
			BestD2 = D2;
			Out.NearestPatch = Patch;
		}
	}
	if (Out.NearestPatch)
	{
		Out.bResourceKnown = true;
		Out.NearestResourceLoc = Out.NearestPatch->GetActorLocation();
		Out.NearestResourceDist = FMath::Sqrt(BestD2);
		Out.NearestResourceStock = Out.NearestPatch->GetStock();
	}

	// Neighbours. Social responsiveness scales the effective range [0.5x, 1.5x].
	const float Range = P.NeighbourRange * (0.5f + Agent->GetGenome().Social);
	const float R2 = Range * Range;
	FVector Sum = FVector::ZeroVector;
	int32 NSame = 0;
	for (const ASWAgent* Other : Agents)
	{
		if (Other == Agent || !Other->IsAlive()) continue;
		const float D2 = FVector::DistSquared2D(Loc, Other->GetActorLocation());
		const float D = FMath::Sqrt(D2);
		Out.NearestAnyAgentDist = FMath::Min(Out.NearestAnyAgentDist, D);
		if (D2 > R2) continue;
		if (Other->GetSpecies() == Agent->GetSpecies())
		{
			NSame++;
			Sum += Other->GetActorLocation();
		}
		else
		{
			Out.OtherSpeciesInRange++;
		}
	}
	Out.SameSpeciesInRange = NSame;
	if (NSame > 0)
	{
		Out.bNeighbourKnown = true;
		Out.NeighbourCentroid = Sum / static_cast<float>(NSame);
	}

	// Trace fields and soil state.
	Out.bOnLand = SWProc::TerrainHeight(Look, Loc.X, Loc.Y) > Look.WaterLevel;

	// Predator study: where the nearest Leviathan is. Computed only when something reads it (the
	// perception ladder's danger bit, the flee action's direction, the study logs); no draw either way.
	if (Settings.PerceptionLevel >= 2 || Settings.bFleeAction || Settings.bStudyLogs)
	{
		Out.NearestLeviathanDist = NearestLeviathanDist(Loc, &Out.AwayFromLeviathan);
		Out.bDangerTrue = Out.NearestLeviathanDist <= Settings.DangerRadius;
		Out.bInHuntedWater = IsInHuntedWater(Loc);
	}
	if (Settings.bTraceFields)
	{
		Out.TraceX = TraceX.Sample(Loc.X, Loc.Y);
		Out.TraceY = TraceY.Sample(Loc.X, Loc.Y);
		Out.bTraceXGradient = TraceX.Gradient(Loc.X, Loc.Y, Out.TraceXGradientDir);
		// Soil percept: a patch this organism can graze (within its ForageRadius, or the trace cell if that
		// is larger) is below half stock. Radius-based since 2026-09-11: Tecton graze from 600 uu, wider
		// than a 267 x 183 uu cell, so a cell test would almost never fire.
		const float SoilReach = FMath::Max(Agent->GetParams().ForageRadius, FMath::Max(TraceY.CellSize(), TraceY.CellSizeY()));
		for (ASWResourcePatch* Patch : Patches)
		{
			const FVector PL = Patch->GetActorLocation();
			if (FVector::Dist2D(PL, Loc) <= SoilReach && Patch->GetStock() < 0.5f * Patch->GetCapacity())
			{
				Out.bPatchInCellNeedsSoil = true;
				break;
			}
		}
	}
}

float ASWWorldManager::SoilAroundPatch(const FVector& PatchLoc) const
{
	const float CellX = TraceY.CellSize(), CellY = TraceY.CellSizeY();
	const float R = FMath::Max(TectonParams.ForageRadius, FMath::Max(CellX, CellY));
	float Best = TraceY.Sample(PatchLoc.X, PatchLoc.Y);   // the patch's own cell always counts
	for (float DY = -R; DY <= R + KINDA_SMALL_NUMBER; DY += CellY)
	{
		for (float DX = -R; DX <= R + KINDA_SMALL_NUMBER; DX += CellX)
		{
			if (DX * DX + DY * DY <= R * R) Best = FMath::Max(Best, TraceY.Sample(PatchLoc.X + DX, PatchLoc.Y + DY));
		}
	}
	return Best;
}

float ASWWorldManager::DepositTraceX(const ASWAgent* Agent, float Amount)
{
	if (!Settings.bTraceFields || !Agent) return 0.f;
	const FVector L = Agent->GetActorLocation();
	// Usefulness is diminishing: new information where there was none, near a stocked resource.
	const float Before = TraceX.Sample(L.X, L.Y);
	TraceX.Deposit(L.X, L.Y, Amount);
	FSWPercept Pc;
	BuildPercept(Agent, Pc);
	return Pc.bResourceKnown ? FMath::Clamp(1.f - Before / FMath::Max(Settings.TraceMax, 0.01f), 0.f, 1.f) : 0.f;
}

float ASWWorldManager::DepositTraceY(const ASWAgent* Agent, float Amount)
{
	if (!Settings.bTraceFields || !Agent) return 0.f;
	const FVector L = Agent->GetActorLocation();
	const float Before = TraceY.Sample(L.X, L.Y);
	TraceY.Deposit(L.X, L.Y, Amount);
	FSWPercept Pc;
	BuildPercept(Agent, Pc);
	return Pc.bPatchInCellNeedsSoil ? FMath::Clamp(1.f - Before / FMath::Max(Settings.TraceMax, 0.01f), 0.f, 1.f) : 0.f;
}

float ASWWorldManager::TakeFromPatch(ASWResourcePatch* Patch, float Amount)
{
	if (!IsValid(Patch)) return 0.f;
	return Patch->Take(Amount);
}

void ASWWorldManager::RegroundAll()
{
	for (ASWAgent* A : Agents) if (IsValid(A)) A->SnapToGround();
	for (ASWResourcePatch* P : Patches)
	{
		if (!IsValid(P)) continue;
		FVector L = P->GetActorLocation();
		L.Z = SWProc::TerrainHeight(Look, L.X, L.Y);
		P->SetActorLocation(L);
		P->SetBankSide(SWProc::BankSide(Look, L.X, L.Y));
	}
}

bool ASWWorldManager::ClampToArena(FVector& Loc) const
{
	const float HX = Settings.WorldHalfSize, HY = SWArenaHalfY(Settings);
	bool bClamped = false;
	if (Loc.X < -HX) { Loc.X = -HX; bClamped = true; }
	if (Loc.X >  HX) { Loc.X =  HX; bClamped = true; }
	if (Loc.Y < -HY) { Loc.Y = -HY; bClamped = true; }
	if (Loc.Y >  HY) { Loc.Y =  HY; bClamped = true; }
	return bClamped;
}

// ---------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------

void ASWWorldManager::SelectAgent(ASWAgent* Agent)
{
	if (IsValid(SelectedAgent)) SelectedAgent->SetSelected(false);
	SelectedAgent = Agent;
	if (IsValid(SelectedAgent)) SelectedAgent->SetSelected(true);
	UE_LOG(LogSymbioticWorld, Log, TEXT("Selection -> %s (sim %.1f)"), IsValid(SelectedAgent) ? *SelectedAgent->GetLabel() : TEXT("none"), SimTime);
}

bool ASWWorldManager::IsAutoSelect() const
{
	return bAutoSelect;
}

void ASWWorldManager::CycleSelection()
{
	if (Agents.Num() == 0) { SelectAgent(nullptr); return; }
	// Prefer Lumen (the demo species); pick the youngest so the audience sees a
	// full lifetime of learning.
	ASWAgent* Best = nullptr;
	for (ASWAgent* A : Agents)
	{
		if (!A->IsAlive() || A->GetSpecies() != ESWSpecies::Lumen || A == SelectedAgent) continue;
		if (!Best || A->GetAge() < Best->GetAge()) Best = A;
	}
	if (!Best) Best = Agents[Rng.RandRange(0, Agents.Num() - 1)];
	SelectAgent(Best);
}

// ---------------------------------------------------------------------------
// Stats + logging
// ---------------------------------------------------------------------------

void ASWWorldManager::ComputeSpeciesStats(ESWSpecies S, FSWSpeciesStats& Out) const
{
	Out = FSWSpeciesStats();
	double SumA = 0, SumA2 = 0, SumE = 0, SumE2 = 0, SumS = 0, SumS2 = 0, SumG = 0, SumEn = 0, SumV = 0, SumV2 = 0;
	for (const ASWAgent* A : Agents)
	{
		if (A->GetSpecies() != S || !A->IsAlive()) continue;
		const FSWGenome& G = A->GetGenome();
		Out.N++;
		SumA += G.Alpha;   SumA2 += G.Alpha * G.Alpha;
		SumE += G.Epsilon; SumE2 += G.Epsilon * G.Epsilon;
		SumS += G.Social;  SumS2 += G.Social * G.Social;
		SumV += G.EnvEffect; SumV2 += G.EnvEffect * G.EnvEffect;
		SumG += A->GetGeneration();
		SumEn += A->GetEnergy();
		Out.MaxGeneration = FMath::Max(Out.MaxGeneration, A->GetGeneration());
		Out.ActionCounts[static_cast<int32>(A->GetCurrentAction())]++;
	}
	if (Out.N == 0) return;
	const double N = Out.N;
	auto Sd = [N](double S1, double S2) { const double V = S2 / N - (S1 / N) * (S1 / N); return static_cast<float>(FMath::Sqrt(FMath::Max(V, 0.0))); };
	Out.MeanAlpha = static_cast<float>(SumA / N);  Out.SdAlpha = Sd(SumA, SumA2);
	Out.MeanEps = static_cast<float>(SumE / N);    Out.SdEps = Sd(SumE, SumE2);
	Out.MeanSocial = static_cast<float>(SumS / N); Out.SdSocial = Sd(SumS, SumS2);
	Out.MeanEnv = static_cast<float>(SumV / N);    Out.SdEnv = Sd(SumV, SumV2);
	Out.MeanGeneration = static_cast<float>(SumG / N);
	Out.MeanEnergy = static_cast<float>(SumEn / N);
}

void ASWWorldManager::RecomputeStats()
{
	ComputeSpeciesStats(ESWSpecies::Lumen, LumenStats);
	ComputeSpeciesStats(ESWSpecies::Tecton, TectonStats);
	PopHistory.Add(LumenStats.N + TectonStats.N);
	if (PopHistory.Num() > 60) PopHistory.RemoveAt(0);
	ExternalCount = 0;
	for (const ASWAgent* A : Agents) if (A->IsAlive() && A->IsExternal()) ExternalCount++;
}

float ASWWorldManager::GetStability() const
{
	if (PopHistory.Num() < 2) return 1.f;
	int32 Mn = PopHistory[0], Mx = PopHistory[0];
	for (int32 V : PopHistory) { Mn = FMath::Min(Mn, V); Mx = FMath::Max(Mx, V); }
	return Mx > 0 ? FMath::Clamp(1.f - (Mx - Mn) / (float)Mx, 0.f, 1.f) : 0.f;
}

void ASWWorldManager::LogTick(float Dt)
{
	if (!Logger.IsOpen()) return;

	AgentLogTimer += Dt;
	if (AgentLogTimer >= Settings.AgentLogInterval)
	{
		AgentLogTimer = 0.f;
		for (const ASWAgent* A : Agents)
		{
			Logger.LogAgent(*A, SimTime, bDrought, Births, Deaths, LumenStats.N, TectonStats.N, ResourceTotalA, ResourceTotalB, GetPolicyName(*A));
		}
	}

	PopLogTimer += Dt;
	if (PopLogTimer >= 5.f)
	{
		PopLogTimer = 0.f;
		RecomputeStats();
		// Where each population stands relative to the river (logging only): mean |Y - main-channel centreline|
		// and the share standing in the water. Their time course is what shows a population leaving the river
		// once the founders' random scatter is over.
		double RiverDistSum[2] = { 0.0, 0.0 };
		int32 InWater[2] = { 0, 0 };
		int32 Counted[2] = { 0, 0 };
		for (const ASWAgent* A : Agents)
		{
			if (!IsValid(A) || !A->IsAlive()) continue;
			const int32 Si = static_cast<int32>(A->GetSpecies());
			RiverDistSum[Si] += A->GetRiverDistance();
			InWater[Si] += A->IsInWater() ? 1 : 0;
			Counted[Si]++;
		}
		const FSWSpeciesStats* Both[2] = { &LumenStats, &TectonStats };
		const ESWSpecies Sp[2] = { ESWSpecies::Lumen, ESWSpecies::Tecton };
		for (int32 i = 0; i < 2; ++i)
		{
			const FSWSpeciesStats& St = *Both[i];
			Logger.LogPopulation(SimTime, Sp[i], St.N, St.MeanAlpha, St.SdAlpha, St.MeanEps, St.SdEps,
				St.MeanSocial, St.SdSocial, St.MeanEnv, St.SdEnv, St.MeanGeneration, St.MaxGeneration, Births, Deaths,
				ResourceTotalA, ResourceTotalB, bDrought, TraceX.Mean(), TraceY.Mean(),
				ExtDecisions[static_cast<int32>(Sp[i])], ExtFallbacks[static_cast<int32>(Sp[i])],
				RiverCrossings[static_cast<int32>(Sp[i])],
				Counted[static_cast<int32>(Sp[i])] ? float(RiverDistSum[static_cast<int32>(Sp[i])] / Counted[static_cast<int32>(Sp[i])]) : 0.f,
				Counted[static_cast<int32>(Sp[i])] ? float(InWater[static_cast<int32>(Sp[i])]) / Counted[static_cast<int32>(Sp[i])] : 0.f,
				ActiveBank, ResourceAByBank[0], ResourceAByBank[1]);
		}
		Logger.Flush();
		Study.Flush();
	}
}

// ---------------------------------------------------------------------------
// External policy servers (docs/POLICY_API.md)
// ---------------------------------------------------------------------------

FString ASWWorldManager::GetPolicyName(const ASWAgent& A) const
{
	const int32 Idx = A.GetPolicyServer();
	if (Idx < 0 || Idx >= PolicyClient.NumServers()) return TEXT("builtin");
	return FString::Printf(TEXT("ext:%s"), *PolicyClient.GetServer(Idx).Name);
}

void ASWWorldManager::AssignPolicy(ASWAgent* A)
{
	if (!A || !PolicyClient.HasServers()) return;
	TArray<int32> Candidates;
	PolicyClient.ServersFor(A->GetSpecies(), Candidates);
	if (Candidates.Num() == 0) return;
	const float Share = FMath::Clamp(Settings.PolicyShare, 0.f, 1.f);
	if (Share <= 0.f) return;
	// Seeded draws only when they decide something: share < 1, or more than one server for the species.
	if (Share < 1.f && Rng.FRand() >= Share) return;
	const int32 Pick = Candidates.Num() == 1 ? Candidates[0] : Candidates[Rng.RandRange(0, Candidates.Num() - 1)];
	A->SetPolicyServer(Pick);
}

// ---------------------------------------------------------------------------
// Server list file (docs/POLICY_API.md, "Adding servers while the sim runs")
// ---------------------------------------------------------------------------

void ASWWorldManager::InitPolicyServers()
{
	PolicyClient.SetTimeoutMs(Settings.PolicyTimeoutMs);
	PolicyClient.SetBackoff(Settings.PolicyTimeoutBackoffAfter, Settings.PolicyBackoffStartSec, Settings.PolicyBackoffMaxSec);
	LaunchPolicySpecs.Reset();
	if (!Settings.PolicyServers.IsEmpty())
	{
		FSWPolicyClient::ParseServerList(Settings.PolicyServers, LaunchPolicySpecs);
	}
	PolicyFilePath.Empty();
	const FString FileSetting = Settings.PolicyServerFile.TrimStartAndEnd();
	if (!FileSetting.IsEmpty())
	{
		PolicyFilePath = FPaths::IsRelative(FileSetting) ? FPaths::Combine(FPaths::ProjectDir(), FileSetting) : FileSetting;
		PolicyFilePath = FPaths::ConvertRelativePathToFull(PolicyFilePath);
		FPaths::NormalizeFilename(PolicyFilePath);
	}
	PolicyFileStamp = FDateTime::MinValue();
	PolicyFileSize = -1;
	bPolicyFileEverPolled = false;
	PolicyFileNextPoll = 0.0;
	PolicyReportNextTime = 0.0;
	PollPolicyFile(true);   // launch entries + whatever the file holds now, applied in one go
}

bool ASWWorldManager::ReadPolicyFile(TArray<FSWPolicyServerSpec>& Out) const
{
	FString Content;
	if (PolicyFilePath.IsEmpty() || !FFileHelper::LoadFileToString(Content, *PolicyFilePath)) return false;
	TArray<FString> Lines;
	Content.ParseIntoArray(Lines, TEXT("\n"), false);   // keep empty lines so the numbers in warnings match the file
	for (int32 i = 0; i < Lines.Num(); ++i)
	{
		FString Line = Lines[i];
		int32 Hash = INDEX_NONE;
		if (Line.FindChar(TEXT('#'), Hash)) Line.LeftInline(Hash);
		Line.TrimStartAndEndInline();   // also drops a trailing '\r'
		if (Line.IsEmpty()) continue;
		FSWPolicyServerSpec S;
		FString Err;
		if (!FSWPolicyClient::ParseServerEntry(Line, S, Err))
		{
			UE_LOG(LogSymbioticWorld, Warning, TEXT("Policy file %s line %d: '%s' skipped: %s"), *PolicyFilePath, i + 1, *Line, *Err);
			continue;
		}
		// The same host:port twice in the file: the later line wins.
		const int32 Existing = Out.IndexOfByPredicate([&S](const FSWPolicyServerSpec& O) { return O.SameServer(S); });
		if (Existing != INDEX_NONE) Out[Existing] = S; else Out.Add(S);
	}
	return true;
}

void ASWWorldManager::PollPolicyFile(bool bForce)
{
	const double Now = FPlatformTime::Seconds();
	if (!bForce)
	{
		if (PolicyFilePath.IsEmpty() || Now < PolicyFileNextPoll) return;
	}
	PolicyFileNextPoll = Now + FMath::Max(Settings.PolicyFilePollSec, 0.25f);

	bool bChanged = !bPolicyFileEverPolled;   // the first poll always applies (launch entries, plus the file if present)
	bool bPresent = false;
	if (!PolicyFilePath.IsEmpty())
	{
		IFileManager& FM = IFileManager::Get();
		const int64 Size = FM.FileSize(*PolicyFilePath);   // -1 when absent
		const FDateTime Stamp = Size >= 0 ? FM.GetTimeStamp(*PolicyFilePath) : FDateTime::MinValue();
		bPresent = Size >= 0;
		if (Size != PolicyFileSize || Stamp != PolicyFileStamp)
		{
			bChanged = true;
			PolicyFileSize = Size;
			PolicyFileStamp = Stamp;
		}
	}
	const bool bFirst = !bPolicyFileEverPolled;
	bPolicyFileEverPolled = true;
	if (!bChanged) return;

	// Effective set: launch entries first (in -SWPolicy order), then file entries; the same host:port in
	// both takes the file's species. Read errors and bad lines never stop the sim.
	TArray<FSWPolicyServerSpec> Desired = LaunchPolicySpecs;
	const FString Source = PolicyFilePath.IsEmpty() ? FString(TEXT("-SWPolicy only, no file")) : FString::Printf(TEXT("file %s"), *PolicyFilePath);
	if (!PolicyFilePath.IsEmpty())
	{
		TArray<FSWPolicyServerSpec> FromFile;
		if (ReadPolicyFile(FromFile))
		{
			for (const FSWPolicyServerSpec& F : FromFile)
			{
				const int32 Existing = Desired.IndexOfByPredicate([&F](const FSWPolicyServerSpec& O) { return O.SameServer(F); });
				if (Existing != INDEX_NONE) Desired[Existing] = F; else Desired.Add(F);
			}
			if (bFirst)
			{
				UE_LOG(LogSymbioticWorld, Log, TEXT("Policy file %s: %d server line(s), polled every %.1f s"), *PolicyFilePath, FromFile.Num(), FMath::Max(Settings.PolicyFilePollSec, 0.25f));
			}
		}
		else if (bFirst)
		{
			UE_LOG(LogSymbioticWorld, Log, TEXT("Policy file not present, watching %s (polled every %.1f s; one host:port=Lumen|Tecton|Both per line)"), *PolicyFilePath, FMath::Max(Settings.PolicyFilePollSec, 0.25f));
		}
		else if (!bPresent)
		{
			UE_LOG(LogSymbioticWorld, Log, TEXT("Policy file %s removed; its servers are dropped, still watching"), *PolicyFilePath);
		}
	}
	ApplyPolicyServerSet(Desired, Source);
}

void ASWWorldManager::ApplyPolicyServerSet(const TArray<FSWPolicyServerSpec>& Desired, const FString& Source)
{
	// Diff against the current effective set; also which species' server sets change at all.
	FString Diff;
	bool bSpeciesChanged[2] = { false, false };
	auto Note = [&bSpeciesChanged](const FSWPolicyServerSpec& S) { if (S.bLumen) bSpeciesChanged[0] = true; if (S.bTecton) bSpeciesChanged[1] = true; };
	for (const FSWPolicyServerSpec& D : Desired)
	{
		const FSWPolicyServerSpec* Old = EffectivePolicySpecs.FindByPredicate([&D](const FSWPolicyServerSpec& O) { return O.SameServer(D); });
		if (!Old)                      { Diff += FString::Printf(TEXT(" +%s=%s"), *D.Name, D.SpeciesLabel()); Note(D); }
		else if (!Old->SameSpecies(D)) { Diff += FString::Printf(TEXT(" ~%s=%s"), *D.Name, D.SpeciesLabel()); Note(*Old); Note(D); }
	}
	for (const FSWPolicyServerSpec& O : EffectivePolicySpecs)
	{
		if (!Desired.FindByPredicate([&O](const FSWPolicyServerSpec& D) { return D.SameServer(O); }))
		{
			Diff += FString::Printf(TEXT(" -%s=%s"), *O.Name, O.SpeciesLabel());
			Note(O);
		}
	}
	if (Diff.IsEmpty())
	{
		if (EffectivePolicySpecs.Num() > 0)
		{
			UE_LOG(LogSymbioticWorld, Log, TEXT("Policy servers: unchanged (%s)"), *Source);
		}
		return;
	}

	TArray<int32> OldToNew;
	PolicyClient.ApplyServerSet(Desired, OldToNew);
	EffectivePolicySpecs = Desired;
	int32 Bound = 0, Unbound = 0;
	RebindPolicies(OldToNew, bSpeciesChanged, Bound, Unbound);
	// The hello lists the served species, so refresh the stored line for the connect of every new server.
	// It is not re-sent to servers already connected: for them a hello means "new run" (the reference
	// server forgets its organisms on hello). StartRun() still sends it to everyone on every reset.
	PolicyClient.SetHello(BuildHelloLine(), /*bSendNow*/ false);
	UE_LOG(LogSymbioticWorld, Log, TEXT("Policy servers:%s (%s); %d server(s); organisms bound %d, unbound %d, external now %d/%d"),
		*Diff, *Source, PolicyClient.NumServers(), Bound, Unbound, ExternalCount, Agents.Num());
}

void ASWWorldManager::RebindPolicies(const TArray<int32>& OldToNew, const bool bSpeciesChanged[2], int32& OutBound, int32& OutUnbound)
{
	OutBound = OutUnbound = 0;
	auto Visit = [&](ASWAgent* A)
	{
		if (!IsValid(A) || !A->IsAlive()) return;
		const int32 Sp = static_cast<int32>(A->GetSpecies());
		const int32 Old = A->GetPolicyServer();
		if (Old >= 0)
		{
			// Follow the server to its new index; drop the binding if the server went away or its species
			// mapping no longer covers this organism.
			int32 New = OldToNew.IsValidIndex(Old) ? OldToNew[Old] : -1;
			if (New >= 0 && !PolicyClient.GetServer(New).Controls(A->GetSpecies())) New = -1;
			A->SetPolicyServer(New);
			if (New < 0)
			{
				OutUnbound++;
				// Cannot happen between frames (a prepared decision is resolved in the same substep), but if a
				// decision were still open it finishes with the built-in bandit and counts as a fallback.
				if (A->IsDecisionDue()) { A->ResolveDecision(nullptr); ExtFallbacks[Sp]++; }
			}
		}
		if (A->GetPolicyServer() < 0 && bSpeciesChanged[Sp])
		{
			// Unbound organism of a species whose server set changed: the birth-time rule decides again.
			// AssignPolicy() draws from the seeded stream only when PolicyShare < 1 or several servers serve
			// the species (a real choice), exactly as at birth; with one server per species and share 1 no
			// draw happens, so a run without any server stays byte-identical. Organisms of a species whose
			// servers did not change are left alone (no repeated share draws on unrelated edits).
			AssignPolicy(A);
			if (A->GetPolicyServer() >= 0) OutBound++;
		}
	};
	for (ASWAgent* A : Agents) Visit(A);
	for (ASWAgent* A : PendingSpawns) Visit(A);
	ExternalCount = 0;
	for (const ASWAgent* A : Agents) if (IsValid(A) && A->IsAlive() && A->IsExternal()) ExternalCount++;
}

// ---------------------------------------------------------------------------
// Live control file (docs/CONTROL_FILE.md)
// ---------------------------------------------------------------------------

void ASWWorldManager::InitControlFile()
{
	ControlFilePath.Empty();
	ControlFileStamp = FDateTime::MinValue();
	ControlFileSize = -1;
	ControlFileCursor = 0;
	ControlFileNextPoll = 0.0;
	LatestNote.Empty();
	const FString FileSetting = Settings.ControlFile.TrimStartAndEnd();
	if (FileSetting.IsEmpty())
	{
		UE_LOG(LogSymbioticWorld, Log, TEXT("control file: disabled (Settings.ControlFile is empty)"));
		return;
	}
	ControlFilePath = FPaths::IsRelative(FileSetting) ? FPaths::Combine(FPaths::ProjectDir(), FileSetting) : FileSetting;
	ControlFilePath = FPaths::ConvertRelativePathToFull(ControlFilePath);
	FPaths::NormalizeFilename(ControlFilePath);

	IFileManager& FM = IFileManager::Get();
	ControlFileSize = FM.FileSize(*ControlFilePath);   // -1 when absent
	ControlFileStamp = ControlFileSize >= 0 ? FM.GetTimeStamp(*ControlFilePath) : FDateTime::MinValue();
	const float PollSec = FMath::Max(Settings.ControlFilePollSec, 0.25f);
	TArray<FString> Existing;
	if (ReadControlLines(Existing))
	{
		ControlFileCursor = Existing.Num();
		UE_LOG(LogSymbioticWorld, Log, TEXT("control file: %s, %d existing lines ignored, watching (polled every %.1f s)"), *ControlFilePath, ControlFileCursor, PollSec);
	}
	else
	{
		UE_LOG(LogSymbioticWorld, Log, TEXT("control file: %s not present, watching (polled every %.1f s; one command per line, see docs/CONTROL_FILE.md)"), *ControlFilePath, PollSec);
	}
}

bool ASWWorldManager::ReadControlLines(TArray<FString>& OutLines) const
{
	OutLines.Reset();
	FString Content;
	if (ControlFilePath.IsEmpty() || !FFileHelper::LoadFileToString(Content, *ControlFilePath)) return false;
	// Only newline-terminated lines count: a line that is still being appended (no newline yet) is left for the
	// next poll, so the cursor never lands in the middle of a command. A trailing CR is dropped by the trim at execution.
	int32 Start = 0;
	for (int32 i = 0; i < Content.Len(); ++i)
	{
		if (Content[i] == TEXT('\n'))
		{
			OutLines.Add(Content.Mid(Start, i - Start));
			Start = i + 1;
		}
	}
	return true;
}

void ASWWorldManager::PollControlFile()
{
	if (ControlFilePath.IsEmpty()) return;
	const double Now = FPlatformTime::Seconds();
	if (Now < ControlFileNextPoll) return;
	ControlFileNextPoll = Now + FMath::Max(Settings.ControlFilePollSec, 0.25f);

	IFileManager& FM = IFileManager::Get();
	const int64 Size = FM.FileSize(*ControlFilePath);
	const FDateTime Stamp = Size >= 0 ? FM.GetTimeStamp(*ControlFilePath) : FDateTime::MinValue();
	if (Size == ControlFileSize && Stamp == ControlFileStamp) return;   // pure stat: nothing else happens
	ControlFileSize = Size;
	ControlFileStamp = Stamp;

	TArray<FString> Lines;
	if (!ReadControlLines(Lines))
	{
		if (ControlFileCursor != 0)
		{
			UE_LOG(LogSymbioticWorld, Log, TEXT("control file: %s removed; cursor reset from %d to 0, still watching"), *ControlFilePath, ControlFileCursor);
			ControlFileCursor = 0;
		}
		ControlFileSeen.Reset();
		return;
	}
	// A rewrite that keeps the line count (truncate + append inside one poll window) is invisible to the
	// cursor alone: if any already-consumed line changed, the file is new content and starts from line 1.
	{
		const int32 Common = FMath::Min(ControlFileCursor, FMath::Min(ControlFileSeen.Num(), Lines.Num()));
		for (int32 i = 0; i < Common; ++i)
		{
			if (!Lines[i].Equals(ControlFileSeen[i]))
			{
				UE_LOG(LogSymbioticWorld, Log, TEXT("control file: %s rewritten (line %d changed); cursor reset to 0"), *ControlFilePath, i + 1);
				ControlFileCursor = 0;
				break;
			}
		}
	}
	if (Lines.Num() < ControlFileCursor)
	{
		UE_LOG(LogSymbioticWorld, Log, TEXT("control file: %s shrank from %d to %d lines; cursor reset to %d (existing lines are not re-executed)"), *ControlFilePath, ControlFileCursor, Lines.Num(), Lines.Num());
		ControlFileCursor = Lines.Num();
		ControlFileSeen = Lines;
		return;
	}
	// Execute every new line once, in file order. The cursor moves before each command, so nothing is replayed.
	while (ControlFileCursor < Lines.Num())
	{
		FString Line = Lines[ControlFileCursor++];
		Line.TrimStartAndEndInline();   // also drops a trailing CR
		if (Line.IsEmpty() || Line.StartsWith(TEXT("#"))) continue;
		ExecuteControlCommand(Line);
	}
	ControlFileSeen = Lines;
}

FString ASWWorldManager::ExecuteControlCommand(const FString& Line)
{
	bool bAccepted = false;
	const FString Result = RunControlCommand(Line, bAccepted);
	if (bAccepted) ControlCommandsExecuted++;
	UE_LOG(LogSymbioticWorld, Log, TEXT("control: %s -> %s"), *Line, *Result);
	// After a reset the logger belongs to the new run, so reset/mode rows land in the run they created.
	Logger.LogCommand(SimTime, Line, Result);
	return Result;
}

void ASWWorldManager::RunDueScheduledCommands()
{
	// Every command whose scheduled time has arrived runs this frame, in ascending scheduled time (the list
	// is kept sorted when a command is queued). Each is removed before it runs, so nothing repeats, and a
	// command that resets the run finds an already-cleared list.
	while (ScheduledCommands.Num() > 0 && ScheduledCommands[0].Time <= SimTime)
	{
		const float Scheduled = ScheduledCommands[0].Time;
		const FString Line = ScheduledCommands[0].Line;   // copied: a reset / mode= empties the array
		ScheduledCommands.RemoveAt(0);
		UE_LOG(LogSymbioticWorld, Log, TEXT("control: scheduled t=%.2f fires at t=%.2f (%d still pending)"), Scheduled, SimTime, ScheduledCommands.Num());
		ExecuteControlCommand(Line);   // the typed-line path: same result text, same UE log line, same commands.csv row
	}
}

void ASWWorldManager::SpawnPendingKillMarks()
{
	// One marker per kill event that has not got one yet. Called from Tick, so a kill that happened
	// several substeps ago in the same frame still gets its plume on that frame.
	if (!Look.bPredationEffects || !FApp::CanEverRender()) return;
	UWorld* W = GetWorld();
	if (!W) return;
	for (FSWKillEvent& K : KillEvents)
	{
		if (K.bSpawned) continue;
		K.bSpawned = true;
		FActorSpawnParameters SpawnParams;
		SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		ASWKillMark* Mark = W->SpawnActor<ASWKillMark>(ASWKillMark::StaticClass(), K.Location, FRotator::ZeroRotator, SpawnParams);
		if (Mark) Mark->Init(this, K.Species, K.AgentId, K.Location, K.Rotation, K.MeshScale);
		// The position is in the log so a take can be framed on a kill it has already seen once
		// (the same seed takes the same organism at the same time and place).
		UE_LOG(LogSymbioticWorld, Log, TEXT("kill marker: %s %s at (%.0f, %.0f, %.0f), t=%.1f"),
			SWSpeciesName(K.Species), *K.Label, K.Location.X, K.Location.Y, K.Location.Z, K.SimTime);
	}
}

void ASWWorldManager::PushLabLine(const FString& Text)
{
	FString Trimmed = Text.TrimStartAndEnd();
	if (Trimmed.IsEmpty()) return;
	// One line per report: a multi-line bridge message would push the others off the panel.
	Trimmed.ReplaceInline(LINE_TERMINATOR, TEXT(" "));
	Trimmed.ReplaceInline(TEXT("\n"), TEXT(" "));
	Trimmed.ReplaceInline(TEXT("\t"), TEXT(" "));
	FSWLabLine Line;
	Line.Text = Trimmed.Left(200);
	Line.SimTime = SimTime;
	LabLines.Add(Line);
	while (LabLines.Num() > 6) LabLines.RemoveAt(0);   // the panel shows the last six, newest last
}

void ASWWorldManager::ClearScheduledCommands(const TCHAR* Reason)
{
	if (ScheduledCommands.Num() == 0) return;
	UE_LOG(LogSymbioticWorld, Log, TEXT("control: %d scheduled command(s) dropped (%s; the new run restarts the logical clock)"),
		ScheduledCommands.Num(), Reason);
	ScheduledCommands.Reset();
}

ASWCameraPawn* ASWWorldManager::GetCameraPawn() const
{
	// The observer camera is the default pawn (ASWGameMode), so the first player controller owns it.
	// A headless -nullrhi run has none: "cam=" / "follow=" are rejected there instead of doing nothing.
	if (const UWorld* W = GetWorld())
	{
		if (APlayerController* PC = W->GetFirstPlayerController())
		{
			return Cast<ASWCameraPawn>(PC->GetPawn());
		}
	}
	return nullptr;
}

namespace
{
	// "A number" for the control grammar. FString::IsNumeric rejects exponents but accepts a lone "-"/"+",
	// so a digit is required as well; the caller parses the value and checks that it is finite.
	bool SWIsNumberArg(const FString& S)
	{
		if (S.IsEmpty() || !S.IsNumeric()) return false;
		for (TCHAR C : S)
		{
			if (FChar::IsDigit(C)) return true;
		}
		return false;
	}
}

FString ASWWorldManager::RunControlCommand(const FString& InLine, bool& bOutAccepted)
{
	bOutAccepted = false;
	FString Line = InLine.TrimStartAndEnd();
	if (Line.IsEmpty()) return TEXT("rejected: empty line");

	// Keyword = everything before the first '=' or space, case-insensitive; the rest is the argument.
	int32 Eq = INDEX_NONE, Sp = INDEX_NONE;
	Line.FindChar(TEXT('='), Eq);
	Line.FindChar(TEXT(' '), Sp);
	int32 Cut = Line.Len();
	if (Eq != INDEX_NONE) Cut = FMath::Min(Cut, Eq);
	if (Sp != INDEX_NONE) Cut = FMath::Min(Cut, Sp);
	const FString Key = Line.Left(Cut).TrimStartAndEnd().ToLower();
	FString Arg = Cut < Line.Len() ? Line.Mid(Cut + 1) : FString();
	Arg.TrimStartAndEndInline();
	bool bHasEq = Eq != INDEX_NONE && Eq == Cut;
	if (!bHasEq && Arg.StartsWith(TEXT("=")))   // "drought = on": spaces around '=' are tolerated
	{
		bHasEq = true;
		Arg.RightChopInline(1);
		Arg.TrimStartAndEndInline();
	}

	auto OnOff = [](const FString& V, bool& bOut, bool& bToggle) -> bool
	{
		const FString L = V.ToLower();
		bToggle = false;
		if (L == TEXT("on") || L == TEXT("1") || L == TEXT("true"))        { bOut = true;  return true; }
		if (L == TEXT("off") || L == TEXT("0") || L == TEXT("false"))      { bOut = false; return true; }
		if (L == TEXT("toggle"))                                            { bToggle = true; return true; }
		return false;
	};

	if (Key == TEXT("note"))
	{
		// Everything after "note=" verbatim (may contain '#', '=', ','). Kept for the HUD / GetLatestNote().
		if (!bHasEq) return TEXT("rejected: note needs '=': note=<text>");
		LatestNote = Arg;
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: note recorded (%d chars)"), Arg.Len());
	}

	if (Key == TEXT("caption"))
	{
		// Everything after "caption=" verbatim (like note=, so '#', '=' and ',' survive): the scenario title
		// a recorded take announces a beat with. Drawn by the HUD for Look.CaptionSeconds; empty text clears
		// it at once. Visual only: nothing here touches the world or the seeded stream.
		if (!bHasEq) return TEXT("rejected: caption=<text> (caption= alone clears it)");
		CaptionText = Arg;
		CaptionRaisedWall = FPlatformTime::Seconds();   // wall clock: a paused take keeps its title on screen
		bOutAccepted = true;
		if (CaptionText.IsEmpty()) return TEXT("ok: caption cleared");
		return FString::Printf(TEXT("ok: caption up for %.1f s (%d chars)"), FMath::Max(Look.CaptionSeconds, 0.f), CaptionText.Len());
	}
	if (Key == TEXT("at"))
	{
		// "at=<sim_time> <command>": queue any other command for an exact logical time (recorded takes,
		// docs/CONTROL_FILE.md). Handled before the comment strip below so the queued line is stored verbatim
		// and obeys its own rules when it runs (a scheduled note= keeps its text, a scheduled drought= does not).
		if (!bHasEq) return TEXT("rejected: at=<sim_time> <command>");
		FString TimeStr, Rest;
		if (!Arg.Split(TEXT(" "), &TimeStr, &Rest)) return TEXT("rejected: at=<sim_time> <command>");
		TimeStr.TrimStartAndEndInline();
		Rest.TrimStartAndEndInline();
		if (!SWIsNumberArg(TimeStr)) return TEXT("rejected: at=<sim_time> <command> (sim_time in logical seconds)");
		const float When = FCString::Atof(*TimeStr);
		if (!FMath::IsFinite(When) || When < 0.f) return TEXT("rejected: at= needs a finite sim_time >= 0");
		if (Rest.IsEmpty()) return TEXT("rejected: at=<sim_time> needs a command to run");
		{
			// No recursion: a scheduled command may not schedule another one.
			int32 REq = INDEX_NONE, RSp = INDEX_NONE;
			Rest.FindChar(TEXT('='), REq);
			Rest.FindChar(TEXT(' '), RSp);
			int32 RCut = Rest.Len();
			if (REq != INDEX_NONE) RCut = FMath::Min(RCut, REq);
			if (RSp != INDEX_NONE) RCut = FMath::Min(RCut, RSp);
			const FString RestKey = Rest.Left(RCut).TrimStartAndEnd();
			if (RestKey.Equals(TEXT("at"), ESearchCase::IgnoreCase)) return TEXT("rejected: at= cannot schedule another at=");
		}
		// Ascending scheduled time; equal times keep the order they were queued in.
		FSWScheduledCommand Item;
		Item.Time = When;
		Item.Line = Rest;
		int32 Insert = ScheduledCommands.Num();
		while (Insert > 0 && ScheduledCommands[Insert - 1].Time > When) Insert--;
		ScheduledCommands.Insert(Item, Insert);
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: queued for t=%.2f (%d pending): %s"), When, ScheduledCommands.Num(), *Rest);
	}

	// Inline "# comment" (a '#' preceded by a space) is dropped for every other command.
	{
		const int32 Hash = Arg.Find(TEXT(" #"));
		if (Hash != INDEX_NONE) { Arg.LeftInline(Hash); Arg.TrimStartAndEndInline(); }
	}

	if (Key == TEXT("drought"))
	{
		bool bWant = false, bToggle = false;
		if (!bHasEq || !OnOff(Arg, bWant, bToggle)) return TEXT("rejected: drought=on|off|toggle");
		if (!bToggle && bWant == bDrought) { bOutAccepted = true; return FString::Printf(TEXT("ok: drought already %s"), bDrought ? TEXT("on") : TEXT("off")); }
		ToggleDrought();   // the P key's path (ASWPlayerController::OnToggleDrought)
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: drought %s at t=%.1f"), bDrought ? TEXT("on") : TEXT("off"), SimTime);
	}
	if (Key == TEXT("pause"))
	{
		bool bWant = false, bToggle = false;
		if (!bHasEq || !OnOff(Arg, bWant, bToggle) || bToggle) return TEXT("rejected: pause=on|off");
		if (bWant == bPaused) { bOutAccepted = true; return FString::Printf(TEXT("ok: already %s"), bPaused ? TEXT("paused") : TEXT("running")); }
		TogglePause();     // the Space key's path (ASWPlayerController::OnTogglePause)
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: %s at t=%.1f"), bPaused ? TEXT("paused") : TEXT("running"), SimTime);
	}
	if (Key == TEXT("speed"))
	{
		if (!bHasEq || Arg.IsEmpty() || !Arg.IsNumeric()) return TEXT("rejected: speed=<float>");
		const float Want = FCString::Atof(*Arg);
		if (!FMath::IsFinite(Want) || Want < 0.f) return TEXT("rejected: speed must be >= 0");
		SetTimeScale(Want);   // the 1/2/3 keys' path (ASWPlayerController::OnSpeed1/10/50); clamps to [0, 1000]
		bOutAccepted = true;
		return FMath::IsNearlyEqual(Want, TimeScale) ? FString::Printf(TEXT("ok: speed %.2fx"), TimeScale)
		                                             : FString::Printf(TEXT("ok: speed %.2fx (requested %.2f, clamped)"), TimeScale, Want);
	}
	if (Key == TEXT("set"))
	{
		if (bHasEq || Arg.IsEmpty()) return TEXT("rejected: set <Scope.Field>=<value> (Scope: Settings, Lumen, Tecton, Genome, Look)");
		int32 Requested = 0;
		const int32 Applied = ApplyParameterOverrides(Arg, &Requested);   // the -SWSet path, on the live objects
		if (Applied == 0) return FString::Printf(TEXT("rejected: 0/%d field(s) set (see the SWSet warning above)"), Requested);
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: %d/%d field(s) set"), Applied, Requested);
	}
	if (Key == TEXT("reset"))
	{
		const FString Prev = RunId;
		const float PrevT = SimTime;
		if (!Arg.IsEmpty())
		{
			FString SeedKey, SeedVal;
			if (bHasEq || !Arg.Split(TEXT("="), &SeedKey, &SeedVal) || SeedKey.TrimStartAndEnd().ToLower() != TEXT("seed"))
				return TEXT("rejected: reset | reset seed=<int>");
			SeedVal.TrimStartAndEndInline();
			if (SeedVal.IsEmpty() || !SeedVal.IsNumeric() || SeedVal.Contains(TEXT("."))) return TEXT("rejected: reset seed=<int>");
			Settings.Seed = FCString::Atoi(*SeedVal);
		}
		ResetRun();   // the R key's path (ASWPlayerController::OnResetRun)
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: run %s ended at t=%.1f; started %s (seed %d, mode %s)"), *Prev, PrevT, *RunId, Settings.Seed, SWModeName(Settings.Mode));
	}
	if (Key == TEXT("mode"))
	{
		const FString M = Arg.ToUpper();
		ESWLearningMode NewMode = ESWLearningMode::LearningEvolution;
		if (!bHasEq || M.Len() != 1) return TEXT("rejected: mode=A|B|C|N");
		else if (M == TEXT("A")) NewMode = ESWLearningMode::LearningOff;
		else if (M == TEXT("B")) NewMode = ESWLearningMode::LearningOn;
		else if (M == TEXT("C")) NewMode = ESWLearningMode::LearningEvolution;
		else if (M == TEXT("N")) NewMode = ESWLearningMode::NeutralControl;
		else return TEXT("rejected: mode=A|B|C|N");
		const FString Prev = RunId;
		const float PrevT = SimTime;
		SetMode(NewMode);   // the M key's path ends here too (CycleMode -> SetMode -> ResetRun)
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: run %s ended at t=%.1f; started %s (mode %s, seed %d)"), *Prev, PrevT, *RunId, SWModeName(Settings.Mode), Settings.Seed);
	}
	if (Key == TEXT("cam"))
	{
		// "cam=x,y,z,pitch,yaw": the -SWCam pose, live. Camera only: no percept, no collision, no seeded draw.
		if (!bHasEq) return TEXT("rejected: cam=x,y,z,pitch,yaw");
		TArray<FString> Parts;
		Arg.ParseIntoArray(Parts, TEXT(","), false);
		if (Parts.Num() != 5) return TEXT("rejected: cam=x,y,z,pitch,yaw (5 numbers)");
		float V[5] = { 0.f, 0.f, 0.f, 0.f, 0.f };
		for (int32 i = 0; i < 5; ++i)
		{
			const FString Num = Parts[i].TrimStartAndEnd();
			if (!SWIsNumberArg(Num)) return TEXT("rejected: cam=x,y,z,pitch,yaw (5 numbers)");
			const float Val = FCString::Atof(*Num);
			if (!FMath::IsFinite(Val)) return TEXT("rejected: cam=x,y,z,pitch,yaw (finite numbers)");
			V[i] = Val;
		}
		ASWCameraPawn* Cam = GetCameraPawn();
		if (!Cam) return TEXT("rejected: no observer camera in this run (a headless -nullrhi run has none)");
		Cam->SetPose(FVector(V[0], V[1], V[2]), FRotator(V[3], V[4], 0.f));
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: camera at %.0f,%.0f,%.0f pitch %.1f yaw %.1f, follow released"), V[0], V[1], V[2], V[3], V[4]);
	}
	if (Key == TEXT("follow"))
	{
		// "follow=Lumen|Tecton|Leviathan|<scientist name>|none": the -SWFollowSpecies / -SWFollowScientist
		// paths, live. Camera only, like every follow.
		if (!bHasEq || Arg.IsEmpty()) return TEXT("rejected: follow=Lumen|Tecton|Leviathan|<scientist name>|none");
		ASWCameraPawn* Cam = GetCameraPawn();
		if (!Cam) return TEXT("rejected: no observer camera in this run (a headless -nullrhi run has none)");
		FString What;
		const bool bSet = Cam->SetFollowSpec(Arg, What);
		if (!bSet) return TEXT("rejected: follow=Lumen|Tecton|Leviathan|<scientist name>|none");
		bOutAccepted = true;
		return FString::Printf(TEXT("ok: follow %s"), *What);
	}
	return TEXT("rejected: unknown command (drought | speed | pause | set | reset | mode | note | caption | at | cam | follow)");
}

namespace
{
	FString JsonStr(const FString& In)
	{
		FString Out;
		Out.Reserve(In.Len() + 2);
		Out += TEXT("\"");
		for (TCHAR C : In)
		{
			switch (C)
			{
			case TEXT('"'):  Out += TEXT("\\\""); break;
			case TEXT('\\'): Out += TEXT("\\\\"); break;
			case TEXT('\n'): Out += TEXT("\\n"); break;
			case TEXT('\r'): Out += TEXT("\\r"); break;
			case TEXT('\t'): Out += TEXT("\\t"); break;
			default:
				if (C < 32) Out += FString::Printf(TEXT("\\u%04x"), static_cast<int32>(C));
				else Out.AppendChar(C);
			}
		}
		Out += TEXT("\"");
		return Out;
	}
	const TCHAR* JsonBool(bool B) { return B ? TEXT("true") : TEXT("false"); }
	FString JsonVec2(const FVector& V) { return FString::Printf(TEXT("[%.1f,%.1f]"), V.X, V.Y); }
	FString JsonDir2(const FVector& V) { return FString::Printf(TEXT("[%.4f,%.4f]"), V.X, V.Y); }
	const TCHAR* BinName(int32 Bin) { return Bin == 0 ? TEXT("LOW") : (Bin == 1 ? TEXT("MID") : TEXT("HIGH")); }
}

FString ASWWorldManager::BuildHelloLine() const
{
	FString Actions;
	for (int32 A = 0; A < SW_NUM_ACTIONS; ++A)
	{
		Actions += FString::Printf(TEXT("%s\"%s\""), A ? TEXT(",") : TEXT(""), SWActionName(static_cast<ESWAction>(A)));
	}
	const FString ModeName = SWModeName(Settings.Mode);
	// Which species each server controls is per server; the hello is shared, so list every served species.
	FString Controls;
	{
		bool bL = false, bT = false;
		for (int32 i = 0; i < PolicyClient.NumServers(); ++i) { bL |= PolicyClient.GetServer(i).bLumen; bT |= PolicyClient.GetServer(i).bTecton; }
		if (bL) Controls += TEXT("\"Lumen\"");
		if (bT) Controls += FString(bL ? TEXT(",") : TEXT("")) + TEXT("\"Tecton\"");
	}
	// Water mask for the embodied field team (Lab/embodiment.py keeps the scientists on land and crosses
	// by jet ski): 200 uu cells over the arena, '1' where the on_land percept would be false. Terrain and
	// arena are fixed for a run, so this is built with the hello (once per run / reset, ~4400 samples).
	FString WaterMask;
	{
		const float Cell = 200.f;
		const float HalfX = Settings.WorldHalfSize, HalfY = SWArenaHalfY(Settings);
		const int32 Cols = FMath::Clamp(FMath::CeilToInt(2.f * HalfX / Cell), 1, 400);
		const int32 Rows = FMath::Clamp(FMath::CeilToInt(2.f * HalfY / Cell), 1, 400);
		FString Data;
		Data.Reserve(Rows * (Cols + 4));
		for (int32 j = 0; j < Rows; ++j)
		{
			Data += j ? TEXT(",\"") : TEXT("\"");
			for (int32 i = 0; i < Cols; ++i)
			{
				const float WX = -HalfX + (i + 0.5f) * Cell, WY = -HalfY + (j + 0.5f) * Cell;
				Data += SWProc::TerrainHeight(Look, WX, WY) > Look.WaterLevel ? TEXT("0") : TEXT("1");
			}
			Data += TEXT("\"");
		}
		WaterMask = FString::Printf(TEXT("{\"cell\":%.0f,\"cols\":%d,\"rows\":%d,\"x0\":%.1f,\"y0\":%.1f,\"data\":[%s]}"),
			Cell, Cols, Rows, -HalfX, -HalfY, *Data);
	}
	return FString::Printf(TEXT("{\"type\":\"hello\",\"protocol\":1,\"actions\":[%s],\"bins\":[\"LOW\",\"MID\",\"HIGH\"],\"species\":[\"Lumen\",\"Tecton\"],")
		TEXT("\"controls\":[%s],\"seed\":%d,\"mode\":\"%c\",\"mode_name\":%s,\"run_id\":%s,\"decision_interval\":%.3f,\"substep\":%.3f,")
		TEXT("\"timeout_ms\":%d,\"share\":%.3f,\"world_half_size\":%.1f,\"world_half_size_y\":%.1f,\"water_mask\":%s,\"max_energy\":{\"Lumen\":%.1f,\"Tecton\":%.1f},")
		TEXT("\"max_age\":{\"Lumen\":%.1f,\"Tecton\":%.1f},\"learning\":\"tabular contextual bandit, gamma 0; the sim keeps updating each organism's own table with every reward\"}"),
		*Actions, *Controls, Settings.Seed, ModeName.Len() > 0 ? ModeName[0] : TEXT('?'), *JsonStr(ModeName), *JsonStr(RunId),
		Settings.DecisionInterval, Settings.LogicalSubstep, PolicyClient.GetTimeoutMs(), Settings.PolicyShare, Settings.WorldHalfSize, SWArenaHalfY(Settings), *WaterMask,
		LumenParams.MaxEnergy, TectonParams.MaxEnergy, LumenParams.MaxAge, TectonParams.MaxAge);
}

FString ASWWorldManager::BuildDecideLine(int32 ServerIdx, const TArray<ASWAgent*>& Due) const
{
	FString Out;
	Out.Reserve(Due.Num() * 700 + 128);
	Out.Appendf(TEXT("{\"type\":\"decide\",\"t\":%.2f,\"step\":%d,\"server\":%s,\"agents\":["), SimTime, StepCounter, *JsonStr(PolicyClient.GetServer(ServerIdx).Name));
	for (int32 n = 0; n < Due.Num(); ++n)
	{
		const ASWAgent& A = *Due[n];
		const FSWPercept& Pc = A.GetPercept();
		const FSWGenome& G = A.GetGenome();
		const FVector Loc = A.GetActorLocation();
		const uint32 Mask = A.GetLastFeasibleMask();
		if (n) Out += TEXT(",");
		Out.Appendf(TEXT("{\"id\":%d,\"species\":\"%s\",\"generation\":%d,\"age\":%.2f,\"energy\":%.3f,\"max_energy\":%.1f,\"bin\":\"%s\",\"bin_index\":%d,\"mask\":["),
			A.GetAgentId(), SWSpeciesName(A.GetSpecies()), A.GetGeneration(), A.GetAge(), A.GetEnergy(), A.GetParams().MaxEnergy,
			BinName(A.GetCurrentEnergyBin()), A.GetCurrentEnergyBin());   // energy bin only: the protocol is unchanged by the perception ladder
		for (int32 a = 0; a < SW_NUM_ACTIONS; ++a) Out.Appendf(TEXT("%s%d"), a ? TEXT(",") : TEXT(""), FSWContextualBandit::IsFeasible(Mask, static_cast<ESWAction>(a)) ? 1 : 0);
		// Reward of the action that just ended (the server's previous choice, or the built-in's on a fallback).
		if (A.HasLastReward())
		{
			Out.Appendf(TEXT("],\"last_action\":\"%s\",\"last_reward\":%.4f,\"last_bin\":\"%s\",\"last_external\":%s,\"decisions\":%d,\"q\":["),
				SWActionName(A.GetCurrentAction()), A.GetLastReward(), BinName(A.GetLastRewardContext() % SW_NUM_ENERGY_BINS), JsonBool(A.WasLastActionExternal()), A.GetDecisionCount());
		}
		else
		{
			Out.Appendf(TEXT("],\"last_action\":null,\"last_reward\":null,\"last_bin\":null,\"last_external\":false,\"decisions\":%d,\"q\":["), A.GetDecisionCount());
		}
		for (int32 b = 0; b < SW_NUM_ENERGY_BINS; ++b)
		{
			Out += b ? TEXT(",[") : TEXT("[");
			for (int32 a = 0; a < SW_NUM_ACTIONS; ++a) Out.Appendf(TEXT("%s%.4f"), a ? TEXT(",") : TEXT(""), A.GetBandit().Value(b, static_cast<ESWAction>(a)));
			Out += TEXT("]");
		}
		Out.Appendf(TEXT("],\"position\":%s,\"heading\":%.1f,\"percept\":{"), *JsonVec2(Loc), A.GetActorRotation().Yaw);
		// Every FSWPercept field by name (plus resource direction; distances are null when nothing is in range).
		Out.Appendf(TEXT("\"energy\":%.3f,\"max_energy\":%.1f,\"resource_known\":%s,"), Pc.Energy, Pc.MaxEnergy, JsonBool(Pc.bResourceKnown));
		if (Pc.bResourceKnown)
		{
			FVector Dir = Pc.NearestResourceLoc - Loc; Dir.Z = 0.f; Dir = Dir.GetSafeNormal();
			Out.Appendf(TEXT("\"resource_loc\":%s,\"resource_dist\":%.1f,\"resource_dir\":%s,\"resource_stock\":%.2f,"), *JsonVec2(Pc.NearestResourceLoc), Pc.NearestResourceDist, *JsonDir2(Dir), Pc.NearestResourceStock);
		}
		else
		{
			Out += TEXT("\"resource_loc\":null,\"resource_dist\":null,\"resource_dir\":null,\"resource_stock\":0,");
		}
		Out.Appendf(TEXT("\"same_species_in_range\":%d,\"other_species_in_range\":%d,\"neighbour_known\":%s,\"neighbour_centroid\":%s,"),
			Pc.SameSpeciesInRange, Pc.OtherSpeciesInRange, JsonBool(Pc.bNeighbourKnown), Pc.bNeighbourKnown ? *JsonVec2(Pc.NeighbourCentroid) : TEXT("null"));
		if (Pc.NearestAnyAgentDist < TNumericLimits<float>::Max()) Out.Appendf(TEXT("\"nearest_any_agent_dist\":%.1f,"), Pc.NearestAnyAgentDist);
		else Out += TEXT("\"nearest_any_agent_dist\":null,");
		const bool bSig = A.HasFreshSignal();
		Out.Appendf(TEXT("\"signal_known\":%s,\"signal_loc\":%s,"), JsonBool(bSig), bSig ? *JsonVec2(A.GetSignalLoc()) : TEXT("null"));
		Out.Appendf(TEXT("\"trace_x\":%.4f,\"trace_y\":%.4f,\"trace_x_gradient\":%s,\"trace_x_gradient_dir\":%s,\"on_land\":%s,\"patch_in_cell_needs_soil\":%s}"),
			Pc.TraceX, Pc.TraceY, JsonBool(Pc.bTraceXGradient), Pc.bTraceXGradient ? *JsonDir2(Pc.TraceXGradientDir) : TEXT("null"),
			JsonBool(Pc.bOnLand), JsonBool(Pc.bPatchInCellNeedsSoil));
		Out.Appendf(TEXT(",\"genome\":{\"alpha\":%.4f,\"epsilon\":%.4f,\"social\":%.4f,\"e\":%.4f}}"), G.Alpha, G.Epsilon, G.Social, G.EnvEffect);
	}
	Out += TEXT("]}");
	return Out;
}

void ASWWorldManager::PolicyExchange()
{
	const int32 NS = PolicyClient.NumServers();
	TArray<TArray<ASWAgent*>> Due;
	Due.SetNum(NS);
	TArray<ASWAgent*> Unserved;
	for (ASWAgent* A : Agents)
	{
		if (!IsValid(A) || !A->IsDecisionDue()) continue;
		const int32 Idx = A->GetPolicyServer();
		if (Idx >= 0 && Idx < NS) Due[Idx].Add(A); else Unserved.Add(A);
	}
	for (ASWAgent* A : Unserved)
	{
		A->ResolveDecision(nullptr);
		ExtFallbacks[static_cast<int32>(A->GetSpecies())]++;
	}

	TArray<FString> Lines;
	Lines.SetNum(NS);
	bool bAny = false;
	for (int32 i = 0; i < NS; ++i)
	{
		// WantsRequest is false while a server is marked not answering and its next probe is not due:
		// building the decide line is the other cost of a wedged server, so skip that too. The
		// organisms then resolve with no external action, exactly as a timeout would have left them.
		if (Due[i].Num() == 0 || !PolicyClient.WantsRequest(i)) continue;
		Lines[i] = BuildDecideLine(i, Due[i]);
		bAny = true;
	}
	TArray<TMap<int32, int32>> Actions;
	if (bAny) PolicyClient.Exchange(StepCounter, Lines, Actions);

	// Resolve in the same order every time (server, then agent order): deterministic given the replies.
	for (int32 i = 0; i < NS; ++i)
	{
		for (ASWAgent* A : Due[i])
		{
			const int32* Idx = Actions.IsValidIndex(i) ? Actions[i].Find(A->GetAgentId()) : nullptr;
			ESWAction Ext = ESWAction::Rest;
			const ESWAction* Ptr = nullptr;
			if (Idx && *Idx >= 0 && *Idx < SW_NUM_ACTIONS) { Ext = static_cast<ESWAction>(*Idx); Ptr = &Ext; }
			const bool bUsedExternal = A->ResolveDecision(Ptr);
			(bUsedExternal ? ExtDecisions : ExtFallbacks)[static_cast<int32>(A->GetSpecies())]++;
		}
	}
}
