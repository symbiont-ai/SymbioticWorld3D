# Predator study

Machinery for one paper: *what predation selects for depends on what prey can perceive*. Every
switch here is **off by default**; with all of them off a run draws, decides and logs exactly what it
did before they existed (the bandit's default 3 x 7 table draws the same 21 values in the same order,
verified against `main` over 200 seeds outside the engine; the engine build itself is not yet verified).

## Hypotheses

| # | Claim | Arms that test it |
|---|---|---|
| H1 | The Leviathan kills with a type II (saturating) functional response; the fitted handling time tracks `LeviathanStrikeCooldown` | Leviathan at cooldown 2.5 / 5 / 10 s |
| H2 | Predation shifts traits differently from matched random mortality | none, cull anywhere, cull water, Leviathan |
| H3 | Prey that cannot perceive the predator evolve higher `social` (dilution) | Leviathan vs cull water vs none, modes C and N |
| H4 | With perception and `flee`, prey learn avoidance and predation deaths fall | perception levels 0 / 1 / 2, flee, null bit |
| H5 | Learned avoidance becomes inherited (Baldwin), faster when learned values are copied (Lamarckian) | inheritance None / Lamarckian / Baldwin x Leviathan / harmless + cull / none |

## How the predator works (unchanged by this study)

The Leviathan (`ASWLeviathan`, `Settings.bLeviathan`) patrols the main river channel. Each logical
substep it:

1. **Hunts**: picks the nearest organism that is in the water, inside the main-channel band
   (2.5 x `RiverWidth` from the centreline) and within `LeviathanSenseRadius` (2400 uu), and keeps it
   until it leaves the water, dies or drifts past 1.25 x the radius. With no prey it patrols with
   seeded random turns and loiters.
2. **Moves** along the channel toward the prey at `LeviathanChaseSpeed` (1500 uu/s; a Lumen walks 350).
3. **Strikes** the nearest in-water organism within `LeviathanStrikeRadius` (600 uu), then waits
   `LeviathanStrikeCooldown` (5 s). One animal therefore takes at most 12 organisms a minute: the
   cooldown is the handling time of H1.

Dry land is always safe; tributaries are wet but out of reach. The organisms themselves never see it:
their bandit context is the energy bin only, and `avoid` moves away from crowding, not from water. That
is what the perception ladder below changes.

## New settings (`Settings.*`, all settable with `--set`)

### Mortality-matched culling (H2)

| Setting | Default | Meaning |
|---|---|---|
| `CullMode` | `Off` | `Anywhere`: a uniformly random living organism; `Water`: a random organism in the water the Leviathan hunts (its strike test plus the channel band) |
| `CullRatePerMin` | 2 | kills per logical minute, as a Poisson process |
| `CullTarget` | `Both` | species filter, like `LeviathanTarget` |
| `bCullCarryOver` | 1 | a kill that finds nobody eligible waits until someone is, so the realised rate tracks the set rate |
| `bCullPauseInDrought` | 1 | mirrors `bLeviathanPauseInDrought` |
| `bLeviathanHarmless` | 0 | the Leviathan hunts and strikes as usual but takes nobody (the miss still starts its cooldown), so the danger cue keeps its statistics and carries no risk |

The culler draws only from its own stream (`Seed * 7919 + 1013`). Deaths are logged with cause
`cull_anywhere` or `cull_water`; no plume or kill-feed entry is shown for them. **Match the rate** to
the Leviathan's realised kill rate on the same seeds: kills with cause `predation` in `deaths.csv`
divided by the non-drought minutes of the Leviathan run.

### Perception ladder and flee (H4)

| Setting | Default | Meaning |
|---|---|---|
| `PerceptionLevel` | 0 | 0: context = energy bin (3 contexts). 1: + in the water (6). 2: + danger bit (12) |
| `DangerRadius` | 2400 | danger = a Leviathan within this horizontal distance |
| `bDangerNullBit` | 0 | replace the danger bit with a coin flip: same table size, no information |
| `DangerNullBitP` | 0.1 | probability the null bit is set; use the real bit's rate (`channel.csv` `danger_true_frac`) |
| `bFleeAction` | 0 | adds `flee` (8th action): feasible in the water or when the context's danger bit is set; walks uphill to dry land, or away from the nearest Leviathan when ashore; ordinary speed and `MoveBurn` |

Context index = `energy_bin + 3 * in_water + 6 * danger`. The null-bit coin comes from its own stream
(`Seed * 7919 + 2027`). `flee` is built-in only: the external policy protocol keeps its seven actions,
and its `bin` fields stay energy bins.

### Inheritance of initial values (H5)

| Setting | Default | Meaning |
|---|---|---|
| `InheritanceMode` | `None` | `Lamarckian`: child Q = lambda x parent's current Q + (1 - lambda) x random init. `Baldwin`: child Q = random init + inherited innate prior per (perception block, action) |
| `Genome.Lambda` | 0 | founders' lambda (Lamarckian); mutates with `LambdaSigma` |
| `LambdaSigma` | 0.03 | per-birth mutation of lambda |
| `InnatePriorSigma` | 0.03 | per-birth mutation of each innate prior (Baldwin; founders start at 0 with `FounderSpread` variation) |

The Baldwin priors are genes: never copied from learning, moved only by mutation and selection. A
block is the context without its energy bin: 0 dry, 1 wet, 2 danger, 3 wet + danger. The extra genes
are drawn only when their arm is on.

### Study logs

`bStudyLogs=1` writes these next to the usual CSVs (observation only, no draw):

| File | Rows | Used for |
|---|---|---|
| `study_settings.csv` | once | which arm the run is |
| `channel.csv` | every `StudyLogInterval` (1 s) | prey in the hunted water (`hunted_eligible`), prey in sense range, cumulative kills by cause, danger-bit rates, flee share, mean social / lambda / innate priors: H1, H3, H5 |
| `exposure.csv` | every 1 s, per organism in the water | position, group size within `StudyGroupRadius` (800 uu), distance to group centroid, periphery rank, nearest Leviathan, genome, context, action: the per-capita risk denominator for H3 |
| `kills.csv` | per predation or cull death | the victim's group geometry at death, traits, killer index (-1 = culler): H2 selectivity, H3 selfish herd |
| `leviathans.csv` | every 1 s, per animal | position, hunting, ready, kills |
| `lifetimes.csv` | per death, any cause | genome incl. lambda and 32 priors, full 12 x 8 Q at birth and at death, visit counts: H4, H5 |

Organisms alive at the end of a run have no `lifetimes.csv` row (right-censored).

## Running the arms

Shared: `--duration 3600 --seed 1 2 3 4 5 6 7 8 9 10 --mode C N`, and in every arm
`BASE = Settings.bStudyLogs=1`.

**Stage 1, blind prey (H1-H3)**

```
python Tools/run_sim.py --mode C N --seed 1 2 3 4 5 6 7 8 9 10 --duration 3600 --set "Settings.bStudyLogs=1"                                    # none
python Tools/run_sim.py --mode C N --seed 1 2 3 4 5 6 7 8 9 10 --duration 3600 --set "Settings.bStudyLogs=1;Settings.bLeviathan=1"             # Leviathan
# measure its kill rate R per minute, then:
python Tools/run_sim.py --mode C N --seed 1 2 3 4 5 6 7 8 9 10 --duration 3600 --set "Settings.bStudyLogs=1;Settings.CullMode=Anywhere;Settings.CullRatePerMin=R"
python Tools/run_sim.py --mode C N --seed 1 2 3 4 5 6 7 8 9 10 --duration 3600 --set "Settings.bStudyLogs=1;Settings.CullMode=Water;Settings.CullRatePerMin=R"
```

**Stage 1b, functional response (H1)**: the Leviathan arm in mode C with
`Settings.LeviathanStrikeCooldown=2.5` and `=10` (5 is Stage 1), spanning prey density with
`Settings.PatchRegenPerSec=4` / `6` / `8`.

**Stage 2, perceiving prey (H4, H5)**: start from
`P = Settings.bStudyLogs=1;Settings.PerceptionLevel=2;Settings.bFleeAction=1`, then

| Arm | add to `--set` |
|---|---|
| Leviathan | `Settings.bLeviathan=1` |
| harmless + cull water | `Settings.bLeviathan=1;Settings.bLeviathanHarmless=1;Settings.CullMode=Water;Settings.CullRatePerMin=R2` |
| none | nothing |

each with `Settings.InheritanceMode=None`, `=Lamarckian;Genome.Lambda=0.1` or `=Baldwin`.
`R2` is the Leviathan's rate **at level 2 with flee** (prey that can flee are caught less).

Ladder and controls, Leviathan on, inheritance None, mode C:
`PerceptionLevel=0`, `=1`, `=2` without flee; `=0;bFleeAction=1` (flee, no perception);
`=2;bFleeAction=1;bDangerNullBit=1;DangerNullBitP=<danger_true_frac>` (null bit).

## Guardrails

- Nothing counts as selection until mode C separates from mode N across seeds (DESIGN.md §7).
- The Leviathan and the culler are perturbations, not species: no genome, no learner, no
  `ESWSpecies` entry.
- `flee` is an action the bandit learns to value; nothing scripts when it is taken.
- Changes to `PerceptionLevel`, `bFleeAction` and `InheritanceMode` mid-run reach only organisms born
  afterwards; set them at launch.
- Not yet verified in the engine: the build, the byte-identical default runs and every arm above.
  First steps on the sim machine: build, then compare a default seed against `main` byte for byte.
