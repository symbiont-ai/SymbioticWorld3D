#include "SWAgent.h"
#include "SWWorldManager.h"
#include "SWResourcePatch.h"
#include "SWProcMesh.h"
#include "SymbioticWorld.h"
#include "ProceduralMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/BoxComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Animation/AnimSequence.h"
#include "SWCreatureMeshComponent.h"
#include "Camera/PlayerCameraManager.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/App.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "UObject/ConstructorHelpers.h"

ASWAgent::ASWAgent()
{
	PrimaryActorTick.bCanEverTick = false;

	// Root: an invisible sphere that only exists so the cursor can pick the organism.
	Mesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("PickSphere"));
	SetRootComponent(Mesh);
	Mesh->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	Mesh->SetCollisionResponseToAllChannels(ECR_Ignore);
	Mesh->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block);
	Mesh->SetCastShadow(false);
	Mesh->SetHiddenInGame(true);
	static ConstructorHelpers::FObjectFinder<UStaticMesh> SphereMesh(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	if (SphereMesh.Succeeded())
	{
		Mesh->SetStaticMesh(SphereMesh.Object);
	}

	Body = CreateDefaultSubobject<UProceduralMeshComponent>(TEXT("Body"));
	Body->SetupAttachment(Mesh);
	Body->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Body->SetCastShadow(true);
	Body->bUseAsyncCooking = true;

	AuthoredBody = CreateDefaultSubobject<USWCreatureMeshComponent>(TEXT("AuthoredBody"));
	AuthoredBody->SetupAttachment(Mesh);
	AuthoredBody->SetAbsolute(true, true, true);
	AuthoredBody->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	AuthoredBody->SetVisibility(false);
	// Poses are sampled by hand from the manager's rendered frame (UpdateAuthoredVisual): the
	// component never ticks (bStartWithTickEnabled would re-enable it at registration) and
	// SetSkeletalMesh must not evaluate a pose inside a birth substep.
	AuthoredBody->PrimaryComponentTick.bStartWithTickEnabled = false;
	AuthoredBody->SetComponentTickEnabled(false);
	AuthoredBody->bUseRefPoseOnInitAnim = true;
	AuthoredBody->bEnableUpdateRateOptimizations = false;
	AuthoredBody->SetBoundsScale(1.25f);

	// Click target for the authored body: a box around its bounds, riding on the visual mesh
	// (the root pick sphere is sized for the procedural bodies and sits at the feet).
	PickBox = CreateDefaultSubobject<UBoxComponent>(TEXT("PickBox"));
	PickBox->SetupAttachment(AuthoredBody);
	PickBox->SetCollisionEnabled(ECollisionEnabled::NoCollision);   // QueryOnly once an authored body exists
	PickBox->SetCollisionResponseToAllChannels(ECR_Ignore);
	PickBox->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block);
	PickBox->SetGenerateOverlapEvents(false);
	PickBox->SetHiddenInGame(true);

	Trail = CreateDefaultSubobject<UProceduralMeshComponent>(TEXT("Trail"));
	Trail->SetupAttachment(Mesh);
	Trail->SetUsingAbsoluteLocation(true);
	Trail->SetUsingAbsoluteRotation(true);
	Trail->SetUsingAbsoluteScale(true);
	Trail->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Trail->SetCastShadow(false);
	Trail->bUseAsyncCooking = true;
}

void ASWAgent::Init(ASWWorldManager* InManager, ESWSpecies InSpecies, const FSWSpeciesParams& InParams,
                    const FSWGenome& InGenome, int32 InId, int32 InParentId, int32 InGeneration, float InEnergy,
                    const ASWAgent* InParent)
{
	Manager = InManager;
	Species = InSpecies;
	Params = InParams;
	Genome = InGenome;
	Genome.Clamp();
	Id = InId;
	ParentId = InParentId;
	Generation = InGeneration;
	Energy = FMath::Clamp(InEnergy, 1.f, Params.MaxEnergy);
	Age = 0.f;
	bAlive = true;

	// Active cells only (3 contexts x 7 actions by default, so the draws are what they always were);
	// the predator study's perception ladder and flee action widen the table (DESIGN.md §1).
	const int32 NumContexts = Manager->GetNumContexts();
	const uint32 ActionMask = Manager->GetBanditActionMask();
	Bandit.InitRandom(Manager->GetRng(), Manager->GetSettings().QInitMax, NumContexts, ActionMask);
	// Predator study: inherited initial values (Settings.InheritanceMode; none by default). No draw here:
	// the extra genes were drawn when the genome was made (FSWGenome::MutateExtras).
	switch (Manager->GetSettings().InheritanceMode)
	{
	case ESWInheritanceMode::Baldwin:
		// Innate priors: genes, never copied from anyone's learning.
		for (int32 C = 0; C < NumContexts; ++C)
			for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
				if (ActionMask & (1u << A)) Bandit.Q[C][A] += Genome.InnatePrior[C / SW_NUM_ENERGY_BINS][A];
		break;
	case ESWInheritanceMode::Lamarckian:
		// The parent's CURRENT values (its lifetime of learning so far), weighted by the child's lambda.
		if (InParent)
		{
			const float L = Genome.Lambda;
			const FSWContextualBandit& PB = InParent->GetBandit();
			for (int32 C = 0; C < NumContexts; ++C)
				for (int32 A = 0; A < SW_NUM_BANDIT_ACTIONS; ++A)
					if (ActionMask & (1u << A)) Bandit.Q[C][A] = L * PB.Q[C][A] + (1.f - L) * Bandit.Q[C][A];
		}
		break;
	default:
		break;
	}
	InitialBandit = Bandit;
	// Thirst (predator study): every organism starts fully watered.
	Hydration = HydrationAtDecision = Manager->GetSettings().MaxHydration;
	bDiedOfThirst = false;

	CurrentAction = ESWAction::Rest;
	CurrentContext = 0;
	EnergyAtDecision = Energy;
	DecisionAccumulator = 0.f;
	bHasPendingUpdate = false;
	DecisionCount = 0;

	// Random initial heading from the seeded stream.
	const float Ang = Manager->GetRng().FRandRange(0.f, 2.f * PI);
	ExploreDir = FVector(FMath::Cos(Ang), FMath::Sin(Ang), 0.f);
	ExploreTimer = Manager->GetRng().FRandRange(2.f, 6.f);

	BuildBody();
	SnapToGround();
	RiverCrossings = 0;
	LastBankSide = LastSide = 0;
	bLastInWater = bPassedCentreInWater = false;
	UpdateRiverCrossing();   // record where it starts; only a later landfall on the other bank counts
	SetActorRotation(ExploreDir.Rotation());
	AuthoredPreviousLocation = GetActorLocation();
	AuthoredPreviousRotation = GetActorQuat();
	UpdateVisual();

	// First decision happens immediately so the agent does not idle for a full interval.
	Decide();
}

void ASWAgent::BuildBody()
{
	Mesh->SetRelativeScale3D(FVector(Params.PickRadius / 50.f));
	AuthoredBody->SetComponentTickEnabled(false);   // after registration and BeginPlay's Activate(), for both paths
	if (BuildAuthoredBody()) return;
	const FSWLookSettings& L = Manager->GetLook();
	// Visual variation uses its own stream so it never perturbs the simulation RNG.
	FRandomStream VisRng(Id * 7919 + L.LookSeed * 131 + (Species == ESWSpecies::Lumen ? 0 : 17));

	SWProc::FMeshData M;
	if (Species == ESWSpecies::Lumen) SWProc::BuildLumen(VisRng, M);
	else                              SWProc::BuildTecton(VisRng, M);
	Body->CreateMeshSection_LinearColor(0, M.Verts, M.Tris, M.Normals, M.UV0, M.Colors, TArray<FProcMeshTangent>(), false);
	Body->SetRelativeScale3D(FVector(Params.MeshScale));
	Body->SetCastShadow(L.bCreatureShadows);

	// Pick sphere sized to the body (engine sphere is 100 uu across).
	Mesh->SetRelativeScale3D(FVector(Params.PickRadius / 50.f));

	UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Materials/M_SW_Creature.M_SW_Creature"));
	if (!Base) Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	if (Base)
	{
		MID = UMaterialInstanceDynamic::Create(Base, this);
		const FLinearColor BodyCol = Species == ESWSpecies::Lumen ? L.LumenBody : L.TectonBody;
		const FLinearColor Glow = Species == ESWSpecies::Lumen ? L.LumenGlow : L.TectonGlow;
		MID->SetVectorParameterValue(TEXT("BodyColor"), BodyCol);
		MID->SetVectorParameterValue(TEXT("EmissiveColor"), Glow);
		MID->SetVectorParameterValue(TEXT("Color"), Glow);   // BasicShapeMaterial fallback
		MID->SetScalarParameterValue(TEXT("PulseSpeed"), Species == ESWSpecies::Lumen ? 2.4f : 0.8f);
		// Tecton: emissive = per-pixel crack network gated by the armour region; Lumen: vertex markings as painted.
		MID->SetScalarParameterValue(TEXT("CrackMode"), Species == ESWSpecies::Lumen ? 0.f : 1.f);
		MID->SetScalarParameterValue(TEXT("CrackScale"), 0.05f);
		MID->SetScalarParameterValue(TEXT("CrackWidth"), 0.10f);
		MID->SetScalarParameterValue(TEXT("Roughness"), Species == ESWSpecies::Lumen ? 0.35f : 0.8f);
		Body->SetMaterial(0, MID);
	}
}

bool ASWAgent::BuildAuthoredBody()
{
	const FSWLookSettings& L = Manager->GetLook();
	if (!L.bAuthoredCreatures) return false;
	// Headless runs (-nullrhi) render nothing: keep the (equally unrendered) procedural body and skip
	// loading ~46 MB of creature content. CSVs are identical either way (DESIGN.md §4).
	if (!FApp::CanEverRender())
	{
		static bool bHeadlessNoted = false;
		if (!bHeadlessNoted)
		{
			bHeadlessNoted = true;
			UE_LOG(LogSymbioticWorld, Log, TEXT("Authored creatures: not loaded (no rendering in this process)"));
		}
		return false;
	}
	// Content/Characters/Symbiotic is imported per machine (Tools/import_symbiotic_creatures.py); a
	// clone without it keeps the procedural bodies. Probe each species once per process and say so
	// once, instead of a quiet soft-load on every birth.
	static bool bMissing[2] = { false, false };
	const int32 SpeciesIdx = Species == ESWSpecies::Lumen ? 0 : 1;
	if (bMissing[SpeciesIdx]) return false;
	const FString Name = SWSpeciesName(Species);
	const FString Folder = FString::Printf(TEXT("/Game/Characters/Symbiotic/%s/"), *Name);
	const uint32 Quiet = LOAD_NoWarn | LOAD_Quiet;
	USkeletalMesh* Asset = LoadObject<USkeletalMesh>(nullptr, *(Folder + TEXT("SK_") + Name), nullptr, Quiet);
	if (!Asset)
	{
		bMissing[SpeciesIdx] = true;
		UE_LOG(LogSymbioticWorld, Log, TEXT("Authored creature %s: no content under %s, procedural body (docs/CREATURE_RENDERING.md)"), *Name, *Folder);
		return false;
	}
	AuthoredIdle = LoadObject<UAnimSequence>(nullptr, *(Folder + TEXT("A_") + Name + TEXT("_Idle")), nullptr, Quiet);
	AuthoredWalk = LoadObject<UAnimSequence>(nullptr, *(Folder + TEXT("A_") + Name + TEXT("_Walk")), nullptr, Quiet);
	UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, *(Folder + TEXT("M_") + Name + TEXT("_Authored")), nullptr, Quiet);
	if (!AuthoredIdle || !AuthoredWalk || !Material || !Asset->GetSkeleton()
		|| AuthoredIdle->GetSkeleton() != Asset->GetSkeleton() || AuthoredWalk->GetSkeleton() != Asset->GetSkeleton())
	{
		bMissing[SpeciesIdx] = true;
		AuthoredIdle = nullptr;
		AuthoredWalk = nullptr;
		UE_LOG(LogSymbioticWorld, Warning, TEXT("Authored creature %s: SK_%s found but SK_%s_Skeleton, A_%s_Idle, A_%s_Walk or M_%s_Authored is missing or on another skeleton; procedural body"),
			*Name, *Name, *Name, *Name, *Name, *Name);
		return false;
	}
	AuthoredBody->SetSkeletalMesh(Asset);
	AuthoredBody->SetCastShadow(L.bCreatureShadows);
	AuthoredBody->SetAnimationMode(EAnimationMode::AnimationSingleNode);
	AuthoredBody->SetComponentTickEnabled(false);
	// Visual scale is independent of the root pick sphere (AuthoredBody is absolute).
	const float WorldScale = Params.MeshScale * (Species == ESWSpecies::Lumen ? L.AuthoredLumenScale : L.AuthoredTectonScale);
	AuthoredBody->SetWorldScale3D(FVector(WorldScale));
	// Click target: the mesh bounds (slightly shrunk so neighbours stay clickable), in the body's own
	// space so it scales and moves with the interpolated visual mesh.
	const FBoxSphereBounds MeshBounds = Asset->GetBounds();
	PickBox->SetRelativeLocation(MeshBounds.Origin);
	PickBox->SetBoxExtent(MeshBounds.BoxExtent * 0.85f);
	PickBox->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	AuthoredTopZ = (MeshBounds.Origin.Z + MeshBounds.BoxExtent.Z) * WorldScale;
	// The Tecton's soles sit 4.1 cm below its root in the export; Lumen is ground-rooted.
	AuthoredSoleClearance = Species == ESWSpecies::Lumen ? 0.f : 4.1f;
	AuthoredBody->ConfigureGrounding(Manager, AuthoredSoleClearance, Params.GroundOffset);
	// Exports are authored nose-forward along +X; the UE FBX importer preserves this axis.
	AuthoredBody->SetRelativeRotation(FRotator::ZeroRotator);
	MID = UMaterialInstanceDynamic::Create(Material, this);
	AuthoredBody->SetMaterial(0, MID);
	Body->SetVisibility(false);
	AuthoredBody->SetVisibility(true);
	AuthoredClip = AuthoredIdle;
	AuthoredTime = FMath::Frac(Id * 0.6180339f) * AuthoredIdle->GetPlayLength();
	// The first pose is sampled by the manager's rendered-frame loop (never inside the birth substep).
	// One log line per species per run (the first Lumen and the first Tecton after every StartRun).
	static FString ReportedRun[2];
	if (ReportedRun[SpeciesIdx] != Manager->GetRunId())
	{
		ReportedRun[SpeciesIdx] = Manager->GetRunId();
		FString LodSizes;
		for (int32 I = 0; I < Asset->GetLODNum(); ++I)
		{
			const FSkeletalMeshLODInfo* Info = Asset->GetLODInfo(I);
			LodSizes += FString::Printf(TEXT("%s%.3f"), I ? TEXT("/") : TEXT(""), Info ? Info->ScreenSize.Default : -1.f);
		}
		const FVector PickSize = MeshBounds.BoxExtent * 2.f * 0.85f * WorldScale;
		UE_LOG(LogSymbioticWorld, Log, TEXT("Authored creature %s: mesh=%s bones=%d LODs=%d (screen sizes %s) scale=%.3f pick box=%.0fx%.0fx%.0fuu idle=%.2fs walk=%.2fs"),
			*Name, *Asset->GetName(), Asset->GetRefSkeleton().GetNum(), Asset->GetLODNum(), *LodSizes, WorldScale,
			PickSize.X, PickSize.Y, PickSize.Z, AuthoredIdle->GetPlayLength(), AuthoredWalk->GetPlayLength());
	}
	return true;
}

void ASWAgent::UpdateAuthoredVisual(float InterpolationDt)
{
	if (!AuthoredClip || !FApp::CanEverRender()) return;
	const float Dt = FMath::Max(Manager->GetSettings().LogicalSubstep, 0.01f);
	const float Alpha = FMath::Clamp(InterpolationDt / Dt, 0.f, 1.f);
	FVector Position = Age > 0.f ? FMath::Lerp(AuthoredPreviousLocation, GetActorLocation(), Alpha) : GetActorLocation();
	// Same ground rule as PlaceAt / SnapToGround, plus the mesh's own sole clearance.
	Position.Z = Manager->GetGroundZ(Position.X, Position.Y) + Params.GroundOffset + AuthoredSoleClearance * AuthoredBody->GetComponentScale().X;
	const FQuat Facing = Age > 0.f ? FQuat::Slerp(AuthoredPreviousRotation, GetActorQuat(), Alpha) : GetActorQuat();
	AuthoredBody->SetWorldLocationAndRotation(Position, Facing);   // every frame: bounds must move so culling can bring it back
	AuthoredPoseElapsed += GetWorld()->GetDeltaSeconds();
	const APlayerCameraManager* Camera = UGameplayStatics::GetPlayerCameraManager(this, 0);
	const float DistanceSq = Camera ? FVector::DistSquared(Camera->GetCameraLocation(), Position) : 0.f;
	const float Interval = DistanceSq > FMath::Square(8000.f) ? 1.f / 15.f : DistanceSq > FMath::Square(4000.f) ? 1.f / 30.f : 1.f / 60.f;
	const bool bFirstPose = PresentedClip == nullptr;
	if (PresentedClip == AuthoredClip && AuthoredPoseElapsed < Interval) return;
	// A body no view (shadow passes included) has drawn for half a second keeps its last pose.
	if (PresentedClip == AuthoredClip && !AuthoredBody->WasRecentlyRendered(0.5f)) return;
	// Keep the cohort de-phased: a per-organism offset on the first sample, then carry the remainder
	// instead of snapping to 0 so organisms born on the same frame do not refresh on the same frames.
	AuthoredPoseElapsed = bFirstPose ? FMath::Frac(Id * 0.6180339f) * Interval : FMath::Max(AuthoredPoseElapsed - Interval, 0.f);
	// LOD selection normally runs in the component tick, which is off here: pull the renderer's
	// screen-size verdict with each pose sample so distant organisms drop to LOD 1 / 2.
	AuthoredBody->UpdateLODStatus();
	if (PresentedClip != AuthoredClip)
	{
		AuthoredBody->SetAnimation(AuthoredClip);
		PresentedClip = AuthoredClip;
	}
	const float Length = FMath::Max(AuthoredClip->GetPlayLength(), KINDA_SMALL_NUMBER);
	const float RenderTime = AuthoredTime - (Age > 0.f ? Dt - InterpolationDt : 0.f) * AuthoredRate;
	AuthoredBody->SetTransitionAlpha((AuthoredTransitionAge - (Dt - InterpolationDt)) / 0.2f);
	AuthoredBody->SetPosition(FMath::Fmod(FMath::Fmod(RenderTime, Length) + Length, Length), false);
	AuthoredBody->TickAnimation(0.f, false);
	AuthoredBody->RefreshBoneTransforms();
	AuthoredBody->MarkRenderDynamicDataDirty();
}

float ASWAgent::GetCreatureGroundError() const
{
	return AuthoredClip ? AuthoredBody->GetGroundError() : 0.f;
}

int32 ASWAgent::GetCreatureLOD() const
{
	return AuthoredClip ? AuthoredBody->GetPredictedLODLevel() : -1;
}

float ASWAgent::GetVisualHeight() const
{
	return AuthoredClip ? AuthoredTopZ : 120.f * Params.MeshScale;   // 120 x MeshScale clears the procedural bodies
}

void ASWAgent::UpdateTrailVisual()
{
	if (!Trail || !Manager || Species != ESWSpecies::Lumen) return;
	const FSWLookSettings& L = Manager->GetLook();
	if (!L.bLumenTrails) return;
	if (!bTrailDirty) return;
	bTrailDirty = false;

	if (!TrailMID)
	{
		UMaterialInterface* Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Game/Materials/M_SW_Trail.M_SW_Trail"));
		if (!Base) Base = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
		if (Base)
		{
			TrailMID = UMaterialInstanceDynamic::Create(Base, this);
			TrailMID->SetVectorParameterValue(TEXT("TrailColor"), L.LumenGlow);
			TrailMID->SetVectorParameterValue(TEXT("Color"), L.LumenGlow);
			TrailMID->SetScalarParameterValue(TEXT("TrailGlow"), L.TrailGlow);
			Trail->SetMaterial(0, TrailMID);
		}
	}

	const int32 N = TrailPoints.Num();
	if (N < 2)
	{
		Trail->ClearAllMeshSections();
		return;
	}
	// Ribbon: two vertices per sample, offset sideways; width and brightness taper toward the tail.
	TArray<FVector> V; TArray<int32> T; TArray<FVector> Nrm; TArray<FVector2D> UV; TArray<FLinearColor> C;
	V.Reserve(N * 2); T.Reserve((N - 1) * 6); Nrm.Reserve(N * 2); UV.Reserve(N * 2); C.Reserve(N * 2);
	for (int32 i = 0; i < N; ++i)
	{
		const float F = N > 1 ? i / (float)(N - 1) : 1.f;          // 0 tail .. 1 head
		const FVector P = TrailPoints[i];
		const FVector Next = TrailPoints[FMath::Min(i + 1, N - 1)];
		const FVector Prev = TrailPoints[FMath::Max(i - 1, 0)];
		FVector Dir = (Next - Prev); Dir.Z = 0.f;
		Dir = Dir.IsNearlyZero() ? FVector::ForwardVector : Dir.GetSafeNormal();
		const FVector Side = FVector::CrossProduct(Dir, FVector::UpVector);
		const float W = L.TrailWidth * Params.MeshScale * (0.15f + 0.85f * F);
		V.Add(P + Side * W); V.Add(P - Side * W);
		Nrm.Add(FVector::UpVector); Nrm.Add(FVector::UpVector);
		UV.Add(FVector2D(0.f, F)); UV.Add(FVector2D(1.f, F));
		// R = emissive mask, G = fade along the ribbon (drives opacity in M_SW_Trail).
		C.Add(FLinearColor(1.f, F, 0.f, 1.f)); C.Add(FLinearColor(1.f, F, 0.f, 1.f));
	}
	for (int32 i = 0; i < N - 1; ++i)
	{
		const int32 A = i * 2, B = A + 1, Cc = A + 2, D = A + 3;
		T.Add(A); T.Add(Cc); T.Add(B);
		T.Add(B); T.Add(Cc); T.Add(D);
	}
	if (Trail->GetNumSections() == 0 || Trail->GetProcMeshSection(0) == nullptr || Trail->GetProcMeshSection(0)->ProcVertexBuffer.Num() != V.Num())
	{
		Trail->CreateMeshSection_LinearColor(0, V, T, Nrm, UV, C, TArray<FProcMeshTangent>(), false);
	}
	else
	{
		Trail->UpdateMeshSection_LinearColor(0, V, Nrm, UV, C, TArray<FProcMeshTangent>());
	}
}

FString ASWAgent::GetLabel() const
{
	return FString::Printf(TEXT("%s-%04d"), Species == ESWSpecies::Lumen ? TEXT("L") : TEXT("T"), Id);
}

float ASWAgent::EffectiveAlpha() const
{
	if (!Manager) return 0.f;
	return Manager->GetSettings().Mode == ESWLearningMode::LearningOff ? 0.f : Genome.Alpha;
}

void ASWAgent::ReceiveSignal(const FVector& Loc, float SimTime)
{
	// Social responsiveness gates acceptance of a received signal.
	if (Manager->GetRng().FRand() < Genome.Social)
	{
		bHasSignal = true;
		SignalLoc = Loc;
		SignalTime = SimTime;
	}
}

int32 ASWAgent::CellIndex(const FVector& Loc) const
{
	const float HalfX = Manager ? Manager->GetSettings().WorldHalfSize : 5000.f;
	const float HalfY = Manager ? SWArenaHalfY(Manager->GetSettings()) : 5000.f;
	const int32 Cells = 24;
	const int32 X = FMath::Clamp(static_cast<int32>((Loc.X + HalfX) / (2.f * HalfX) * Cells), 0, Cells - 1);
	const int32 Y = FMath::Clamp(static_cast<int32>((Loc.Y + HalfY) / (2.f * HalfY) * Cells), 0, Cells - 1);
	return Y * Cells + X;
}

bool ASWAgent::Step(float Dt)
{
	if (!bAlive || !Manager) return false;
	AuthoredPreviousLocation = GetActorLocation();
	AuthoredPreviousRotation = GetActorQuat();

	Age += Dt;
	DecisionAccumulator += Dt;
	bMovedThisStep = false;

	ApplyAction(Dt);
	UpdateGait(Dt);
	if (bMovedThisStep) UpdateRiverCrossing();

	// Trail sampling on the logical clock so the ribbon spans the same sim distance at any time scale.
	if (Species == ESWSpecies::Lumen && Manager->GetLook().bLumenTrails)
	{
		TrailTimer += Dt;
		if (TrailTimer >= Manager->GetLook().TrailSampleInterval)
		{
			TrailTimer = 0.f;
			const int32 MaxPts = FMath::Max(Manager->GetLook().TrailSamples, 2);
			if (bMovedThisStep)
			{
				TrailPoints.Add(GetActorLocation() + FVector(0.f, 0.f, 28.f * Params.MeshScale));
				if (TrailPoints.Num() > MaxPts) TrailPoints.RemoveAt(0);
				bTrailDirty = true;
			}
			else if (TrailPoints.Num() > 0)
			{
				TrailPoints.RemoveAt(0);   // standing still: the trail fades away from the tail
				bTrailDirty = true;
			}
		}
	}

	// Novelty bookkeeping (cheap; only affects reward if WeightNovelty > 0).
	if (Manager->GetSettings().WeightNovelty > 0.f)
	{
		const int32 Cell = CellIndex(GetActorLocation());
		if (!VisitedCells.Contains(Cell))
		{
			VisitedCells.Add(Cell);
			NoveltyThisInterval = 1.f;
		}
	}

	// Death rules. In the neutral control starvation is disabled so that
	// selection is removed entirely (see ESWLearningMode::NeutralControl).
	const bool bNeutral = Manager->GetSettings().Mode == ESWLearningMode::NeutralControl;

	// Thirst (predator study, Settings.bThirst): hydration drains, any water refills it, and in every
	// mode but N an organism that runs dry dies. Nothing here runs, or draws, with thirst off.
	if (Manager->GetSettings().bThirst)
	{
		const FSWRunSettings& TS = Manager->GetSettings();
		const FVector HereLoc = GetActorLocation();
		const bool bWetHere = SWProc::TerrainHeight(Manager->GetLook(), HereLoc.X, HereLoc.Y) <= Manager->GetLook().WaterLevel;
		Hydration -= TS.ThirstRate * Dt;
		if (bWetHere) Hydration += TS.DrinkRate * Dt;
		Hydration = FMath::Clamp(Hydration, 0.f, TS.MaxHydration);
		if (bNeutral) Hydration = FMath::Max(Hydration, 0.5f);
		else if (Hydration <= 0.f)
		{
			bDiedOfThirst = true;
			bAlive = false;
			return false;
		}
	}
	if (bNeutral)
	{
		Energy = FMath::Max(Energy, 0.5f);
	}
	if (Age >= Params.MaxAge || (!bNeutral && Energy <= 0.f))
	{
		bAlive = false;
		return false;
	}

	if (DecisionAccumulator >= Manager->GetSettings().DecisionInterval)
	{
		DecisionAccumulator -= Manager->GetSettings().DecisionInterval;
		Decide();
	}

	// Reproduction is energy-gated (except neutral mode, where the manager
	// schedules fitness-independent births itself).
	if (!bNeutral && Age >= Params.MinReproAge && Energy >= Params.ReproThreshold)
	{
		Manager->TryReproduce(this);
	}

	UpdateVisual();
	return true;
}

void ASWAgent::Decide()
{
	const FSWRunSettings& S = Manager->GetSettings();

	// 1) Credit the action taken over the last interval with the reward that
	//    accrued during it. Reward is energy change (scaled) + optional novelty.
	if (bHasPendingUpdate)
	{
		const float DEnergy = (Energy - EnergyAtDecision) / FMath::Max(S.RewardScale, 1e-3f);
		LastReward = S.WeightEnergy * DEnergy + S.WeightNovelty * NoveltyThisInterval + S.WeightInteraction * InteractionThisInterval;
		if (S.bThirst)
		{
			// Predator study: drinking is rewarded through the change in hydration, like eating through energy.
			LastReward += S.WeightHydration * (Hydration - HydrationAtDecision) / FMath::Max(S.RewardScale, 1e-3f);
		}
		Bandit.Update(CurrentContext, CurrentAction, LastReward, EffectiveAlpha());
		LastRewardContext = CurrentContext;
		bLastRewardValid = true;
	}
	else
	{
		bLastRewardValid = false;
	}
	NoveltyThisInterval = 0.f;
	InteractionThisInterval = 0.f;

	// 2) Sense, gate.
	PrepareDecision();
	EnergyAtDecision = Energy;
	HydrationAtDecision = Hydration;
	bHasPendingUpdate = true;
	DecisionCount++;

	// 3) Select. An organism assigned to a policy server leaves the choice open: the manager
	//    batches every due organism into one request per server after this substep's agent
	//    loop and calls ResolveDecision() with the reply (or without one). CurrentAction keeps
	//    the finished action until then; nothing is applied in between.
	if (PolicyServer >= 0)
	{
		bAwaitingExternal = true;
		return;
	}
	ResolveDecision(nullptr);
}

void ASWAgent::PrepareDecision()
{
	Manager->BuildPercept(this, Percept);
	// The energy bin alone unless the predator study's perception ladder is on (Settings.PerceptionLevel).
	// The only draw is the danger null-bit control's coin, from its own stream, never the simulation's.
	CurrentContext = Manager->ComputeContext(Percept);
	LastFeasibleMask = BuildFeasibleMask();
}

bool ASWAgent::ResolveDecision(const ESWAction* ExternalAction)
{
	const FSWRunSettings& S = Manager->GetSettings();
	bAwaitingExternal = false;

	const bool bUseExternal = ExternalAction != nullptr && FSWContextualBandit::IsFeasible(LastFeasibleMask, *ExternalAction);
	if (bUseExternal)
	{
		CurrentAction = *ExternalAction;
		bLastExplored = false;
	}
	else
	{
		// Built-in tabular contextual bandit: epsilon-greedy over the feasible set.
		CurrentAction = Bandit.Select(CurrentContext, LastFeasibleMask, Genome.Epsilon, Manager->GetRng(), bLastExplored);
	}
	bLastActionExternal = bUseExternal;

	// Modify: one deposit per decision. Lumen writes Trace X (information), Tecton writes Trace Y (soil).
	if (CurrentAction == ESWAction::Modify)
	{
		const float Scale = Genome.EnvScale();   // inherited e: deposit strength
		if (Species == ESWSpecies::Lumen) InteractionThisInterval += Manager->DepositTraceX(this, S.TraceXDeposit * Scale);
		else                              InteractionThisInterval += Manager->DepositTraceY(this, S.TraceYDeposit * Scale);
	}

	if (CurrentAction == ESWAction::Explore)
	{
		// Re-roll heading occasionally so Explore is a random walk, not a straight line.
		ExploreTimer -= S.DecisionInterval;
		if (ExploreTimer <= 0.f)
		{
			const float Ang = Manager->GetRng().FRandRange(0.f, 2.f * PI);
			ExploreDir = FVector(FMath::Cos(Ang), FMath::Sin(Ang), 0.f);
			ExploreTimer = Manager->GetRng().FRandRange(2.f, 6.f);
		}
	}
	return bUseExternal;
}

bool ASWAgent::HasFreshSignal() const
{
	return bHasSignal && Manager && (Manager->GetSimTime() - SignalTime) < 12.f;
}

uint32 ASWAgent::BuildFeasibleMask() const
{
	uint32 Mask = 0;
	Mask |= FSWContextualBandit::Bit(ESWAction::Rest);
	Mask |= FSWContextualBandit::Bit(ESWAction::Explore);

	if (Percept.bResourceKnown && Percept.NearestResourceStock > 0.5f)
	{
		Mask |= FSWContextualBandit::Bit(ESWAction::Forage);
	}

	const float SimTime = Manager->GetSimTime();
	const bool bFreshSignal = bHasSignal && (SimTime - SignalTime) < 12.f;
	if (bFreshSignal || Percept.bNeighbourKnown)
	{
		Mask |= FSWContextualBandit::Bit(ESWAction::Follow);
	}
	if (Percept.NearestAnyAgentDist < Params.CrowdRadius)
	{
		Mask |= FSWContextualBandit::Bit(ESWAction::Avoid);
	}
	// Flee (predator study, Settings.bFleeAction): in the water, or when the context's danger bit is set.
	// Uses the bit the context uses (the null bit in that control arm), so the mask leaks no information
	// the context does not carry.
	if (Manager->GetSettings().bFleeAction && (!Percept.bOnLand || Percept.bDangerPerceived))
	{
		Mask |= FSWContextualBandit::Bit(ESWAction::Flee);
	}
	// Drink (predator study, Settings.bThirst): only when thirsty enough.
	{
		const FSWRunSettings& TS = Manager->GetSettings();
		if (TS.bThirst && Hydration < TS.DrinkBelow * TS.MaxHydration)
		{
			Mask |= FSWContextualBandit::Bit(ESWAction::Drink);
		}
	}
	// Signal: only meaningful if there is something to signal about and someone to hear it.
	if (Species == ESWSpecies::Lumen && Percept.bResourceKnown && Percept.SameSpeciesInRange > 0)
	{
		Mask |= FSWContextualBandit::Bit(ESWAction::Signal);
	}
	// Modify: Lumen deposits an information marker (only meaningful with a stocked
	// resource in range); Tecton works the soil (only on land, with some energy).
	if (Manager->GetSettings().bTraceFields)
	{
		if (Species == ESWSpecies::Lumen && Percept.bResourceKnown)
		{
			Mask |= FSWContextualBandit::Bit(ESWAction::Modify);
		}
		else if (Species == ESWSpecies::Tecton && Percept.bOnLand && Energy > 0.25f * Params.MaxEnergy)
		{
			Mask |= FSWContextualBandit::Bit(ESWAction::Modify);
		}
	}
	return Mask;
}

void ASWAgent::ApplyAction(float Dt)
{
	const FSWRunSettings& S = Manager->GetSettings();
	float Burn = Params.BasalBurn;

	switch (CurrentAction)
	{
	case ESWAction::Rest:
		break;

	case ESWAction::Explore:
		MoveAlong(ExploreDir, Dt);
		Burn += Params.MoveBurn;
		break;

	case ESWAction::Forage:
		if (Percept.NearestPatch)
		{
			const float Dist = FVector::Dist2D(GetActorLocation(), Percept.NearestPatch->GetActorLocation());
			if (Dist > Params.ForageRadius)
			{
				MoveToward(Percept.NearestPatch->GetActorLocation(), Dt);
				Burn += Params.MoveBurn;
			}
			else
			{
				const float Want = FMath::Min(Params.ForageRate * Dt, Params.MaxEnergy - Energy);
				Energy += Manager->TakeFromPatch(Percept.NearestPatch, Want);
			}
		}
		break;

	case ESWAction::Follow:
	{
		const bool bFreshSignal = bHasSignal && (Manager->GetSimTime() - SignalTime) < 12.f;
		if (bFreshSignal)
		{
			MoveToward(SignalLoc, Dt);
			if (FVector::Dist2D(GetActorLocation(), SignalLoc) < Params.ForageRadius) bHasSignal = false;
		}
		else if (Percept.bNeighbourKnown)
		{
			MoveToward(Percept.NeighbourCentroid, Dt);
		}
		else if (Percept.bTraceXGradient && Percept.TraceX >= S.TraceXFollowMin)
		{
			MoveAlong(Percept.TraceXGradientDir, Dt);   // follow the information trail
		}
		Burn += Params.MoveBurn;
		break;
	}

	case ESWAction::Modify:
		Burn += S.ModifyBurn * Genome.EnvScale();   // stationary; the deposit happened at decision time; cost scales with e
		break;

	case ESWAction::Avoid:
		if (Percept.bNeighbourKnown)
		{
			FVector Away = GetActorLocation() - Percept.NeighbourCentroid;
			Away.Z = 0.f;
			if (Away.SizeSquared() < 1.f) Away = ExploreDir;
			MoveAlong(Away.GetSafeNormal(), Dt);
		}
		else
		{
			MoveAlong(ExploreDir, Dt);
		}
		Burn += Params.MoveBurn;
		break;

	case ESWAction::Flee:
		// Ordinary walking speed and cost: fleeing buys position, not speed.
		MoveAlong(FleeDirection(), Dt);
		Burn += Params.MoveBurn;
		break;

	case ESWAction::Drink:
	{
		// Walk straight across the valley to the main channel and stand in it; the water itself does the
		// drinking (Step). The side streams quench thirst too, but this action does not know where they are.
		const FSWLookSettings& DL = Manager->GetLook();
		const FVector Here = GetActorLocation();
		if (SWProc::TerrainHeight(DL, Here.X, Here.Y) > DL.WaterLevel)
		{
			MoveToward(FVector(Here.X, SWProc::RiverCenterY(DL, Here.X), Here.Z), Dt);
			Burn += Params.MoveBurn;
		}
		break;
	}

	case ESWAction::Signal:
		Burn += Params.SignalBurn;
		// Broadcast is performed once per decision by the manager (see StepWorld).
		break;

	default:
		break;
	}

	Energy -= Burn * Dt;
	Energy = FMath::Min(Energy, Params.MaxEnergy);
}

FVector ASWAgent::FleeDirection() const
{
	const FSWLookSettings& L = Manager->GetLook();
	const FVector Loc = GetActorLocation();
	const float CentreY = SWProc::RiverCenterY(L, Loc.X);
	const FVector AwayFromRiver(0.f, Loc.Y >= CentreY ? 1.f : -1.f, 0.f);
	const bool bWet = SWProc::TerrainHeight(L, Loc.X, Loc.Y) <= L.WaterLevel;
	if (bWet)
	{
		// Uphill: central differences over 150 uu (wider than the +-70 uu floor noise's detail), so the
		// step heads for the nearest rising bank of whichever channel (main or tributary) it stands in.
		const float H = 150.f;
		FVector Grad(SWProc::TerrainHeight(L, Loc.X + H, Loc.Y) - SWProc::TerrainHeight(L, Loc.X - H, Loc.Y),
		             SWProc::TerrainHeight(L, Loc.X, Loc.Y + H) - SWProc::TerrainHeight(L, Loc.X, Loc.Y - H), 0.f);
		if (Grad.Size() > 1.f) return Grad.GetSafeNormal();
		return AwayFromRiver;
	}
	// Ashore with the danger bit set: away from the nearest Leviathan if one is known, else from the river.
	if (!Percept.AwayFromLeviathan.IsNearlyZero()) return Percept.AwayFromLeviathan;
	return AwayFromRiver;
}

void ASWAgent::PlaceAt(FVector Loc, const FVector& Facing)
{
	Loc.Z = Manager->GetGroundZ(Loc.X, Loc.Y) + Params.GroundOffset;
	SetActorLocation(Loc);
	FVector F = Facing; F.Z = 0.f;
	if (!F.IsNearlyZero()) SetActorRotation(F.Rotation());
	bMovedThisStep = true;
}

void ASWAgent::SnapToGround()
{
	if (!Manager) return;
	FVector Loc = GetActorLocation();
	Loc.Z = Manager->GetGroundZ(Loc.X, Loc.Y) + Params.GroundOffset;
	SetActorLocation(Loc);
}

void ASWAgent::MoveToward(const FVector& Target, float Dt)
{
	FVector Dir = Target - GetActorLocation();
	Dir.Z = 0.f;
	const float Dist = Dir.Size();
	if (Dist < 1.f) return;
	Dir /= Dist;
	const float StepLen = FMath::Min(Params.MoveSpeed * Dt, Dist);
	FVector Loc = GetActorLocation() + Dir * StepLen;
	Manager->ClampToArena(Loc);
	PlaceAt(Loc, Dir);
}

void ASWAgent::MoveAlong(const FVector& Dir, float Dt)
{
	FVector Loc = GetActorLocation() + Dir * Params.MoveSpeed * Dt;
	const bool bClamped = Manager->ClampToArena(Loc);
	if (bClamped)
	{
		// Bounce off the arena edge: point back toward the centre with some jitter.
		FVector ToCentre = -Loc;
		ToCentre.Z = 0.f;
		const float Ang = Manager->GetRng().FRandRange(-0.8f, 0.8f);
		ExploreDir = ToCentre.GetSafeNormal().RotateAngleAxis(FMath::RadiansToDegrees(Ang), FVector::UpVector);
	}
	PlaceAt(Loc, Dir);
}

void ASWAgent::UpdateRiverCrossing()
{
	// A river crossing is bank to bank across the MAIN channel: the organism reaches dry land on the other
	// side of the channel's centreline (SWProc::RiverCenterY) from the dry land it last stood on, having
	// passed the centreline between two positions that were both in the water. Wading in and back out on the
	// same bank is not a crossing; a tributary is not either (both of its banks lie on the same side of the
	// main channel); nor is walking over ground where the centreline leaves the water (the valley ends rise).
	// Called on Init and on every substep in which the organism moved (nothing else changes its X/Y). A pure
	// function of position: no seeded draw, and nothing reads the count back into behaviour. Ported from
	// branch claude/river-crossings (2026-09-14), where it measured 0-2 crossings per run in mode C.
	const FSWLookSettings& L = Manager->GetLook();
	const FVector Loc = GetActorLocation();
	const float CentreY = SWProc::RiverCenterY(L, Loc.X);
	const int8 Side = Loc.Y >= CentreY ? 1 : -1;
	RiverDistance = FMath::Abs(Loc.Y - CentreY);   // position logging (agents.csv / population.csv)
	const bool bInWater = SWProc::TerrainHeight(L, Loc.X, Loc.Y) <= L.WaterLevel;
	if (bInWater && bLastInWater && LastSide != 0 && Side != LastSide)
	{
		bPassedCentreInWater = true;
	}
	if (!bInWater)
	{
		if (LastBankSide != 0 && Side != LastBankSide && bPassedCentreInWater) RiverCrossings++;
		LastBankSide = Side;
		bPassedCentreInWater = false;
	}
	LastSide = Side;
	bLastInWater = bInWater;
}

void ASWAgent::UpdateGait(float Dt)
{
	if (AuthoredClip)
	{
		UAnimSequence* Next = bMovedThisStep ? AuthoredWalk : AuthoredIdle;
		if (Next != AuthoredClip)
		{
			AuthoredBody->BeginPoseTransition();
			AuthoredClip = Next;
			// Id-derived phase (no seeded draw): founders that start walking on the same substep
			// would otherwise march in lock-step.
			AuthoredTime = FMath::Frac(Id * 0.6180339f) * FMath::Max(Next->GetPlayLength(), KINDA_SMALL_NUMBER);
			AuthoredTransitionAge = 0.f;
		}
		const float Length = FMath::Max(AuthoredClip->GetPlayLength(), KINDA_SMALL_NUMBER);
		const float Distance = FVector::Dist2D(AuthoredPreviousLocation, GetActorLocation());
		const float Stride = (Species == ESWSpecies::Lumen ? 125.f : 100.f) * AuthoredBody->GetComponentScale().X;
		AuthoredRate = bMovedThisStep ? Distance * Length / FMath::Max(Dt * Stride, 0.001f) : 1.f;
		AuthoredTime = FMath::Fmod(AuthoredTime + Dt * AuthoredRate, Length);
		AuthoredTransitionAge += Dt;
		return;
	}
	// Body bob + slight pitch while moving; settles when still. Purely visual.
	if (bMovedThisStep)
	{
		GaitPhase += Dt * Params.GaitFrequency * 2.f * PI;
		if (GaitPhase > 2.f * PI) GaitPhase -= 2.f * PI;
	}
	else
	{
		GaitPhase = FMath::FInterpTo(GaitPhase, 0.f, Dt, 4.f);
	}
	const float Bob = Params.GaitAmplitude * FMath::Abs(FMath::Sin(GaitPhase));
	const float Pitch = 2.5f * FMath::Sin(GaitPhase);
	Body->SetRelativeLocation(FVector(0.f, 0.f, Bob));
	Body->SetRelativeRotation(FRotator(Pitch, 0.f, 0.f));
}

void ASWAgent::SetSelected(bool bInSelected)
{
	bSelected = bInSelected;
	UpdateVisual();
}

void ASWAgent::UpdateVisual()
{
	if (!MID || !Manager) return;
	const FSWLookSettings& L = Manager->GetLook();
	// Glow tracks energy; signalling organisms flare; the selected one is brighter.
	const float E = FMath::Clamp(Energy / FMath::Max(Params.MaxEnergy, 1.f), 0.f, 1.f);
	float Strength = L.CreatureGlow * (0.3f + 0.7f * E) * (!AuthoredClip && Species == ESWSpecies::Tecton ? 1.8f : 1.f);
	if (IsSignalling()) Strength *= L.SignalGlowBoost;
	if (bSelected) Strength *= 1.6f;
	MID->SetScalarParameterValue(TEXT("EmissiveStrength"), Strength);
	// BasicShapeMaterial fallback: brightness as colour.
	const FLinearColor Glow = Species == ESWSpecies::Lumen ? L.LumenGlow : L.TectonGlow;
	MID->SetVectorParameterValue(TEXT("Color"), Glow * (0.25f + 0.75f * E));
}
