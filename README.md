# RakErosion

RakErosion is a client-side mod for Dirt Town. Flowing water wears away soft ground and settles it downstream. Rock,
gravel, and ore stay. Erosion works on any map, including Workshop maps, because it reads each map's own ground, water,
and materials.

**The mod changes the terrain in your save.** Back up the save before you try it.

## Requirements

- Dirt Town, Steam build `27535554` (game ID `8bc760ee0dcf`). The mod stays inactive on any other build.
- [Dirt Town Mod Loader](https://github.com/veilednet/DirtTownModLoader/releases) 4.1.0 or later, which supports that build. The mod was developed on
  loader 4.0.6 with a patch for the build, and it hasn't been tested on 4.1.
- A CPU with AVX2.
- Optional: an NVIDIA GPU, RTX 30 series or later, for the 25 cm solver.

Version 0.7.7 passes the offline tests. Its handling of soil between two saves hasn't been tested in a live game.

## Install

This repository contains source code only, so build the DLL first.

1. [Build the mod](#build-and-test).
2. Close the game.
3. In the `mods` folder next to `dirttown.exe`, create a folder named `rak_erosion`.
4. Copy `mod\mod.toml` and `mod\rak_erosion.dll` into that folder.

## Use it

1. Load a site.
2. Press **Control+F9**. The first time on a map, the mod rebuilds the map's original ground in the background. On
   Valley this takes about four minutes, and the game keeps its frame rate. The mod saves a copy in
   `mod_configs\rak_erosion`, about 14 MB for Valley, so later visits load it in under a second.
3. The mod reads the water and estimates the currents. On large maps this can take another minute.
   After erosion starts, press **Control+F9** again to stop.

**Erosion starts off on every site.** Press the erosion key to stop it. Stay on the site until the mod confirms
that it has finished. It writes the largest changes first and waits for its co-op queue to drain. You can press
the key again during settling to resume. Leaving early discards unwritten changes. The game saves changes that
reached the ground.

The river falls while the soil settles, so the ground can refuse a change that was planned for a bank that is now dry. The
mod tries such a change twice, 10 seconds apart, and then ends. You can restart erosion to reuse the waiting soil.

### Choose a speed

To change the key or speed, edit `mod_configs\rak_erosion.ini`. You can also install
[Mod Settings](https://github.com/DrRak72/dirt-town-mod-settings), press **Control+Insert** in a match, and select
**RakErosion**.

| Speed | What to expect |
| --- | --- |
| 1 | Field-rate estimate for the soil. The closest setting to natural time. |
| 20 (default) | Faster bed and bank changes while sand and mud still settle at their usual rates. |
| 200 | Upper end of the normal carrying capacity. |
| 201 to 10,000 | Time lapse. The amount each grain represents grows with speed, up to 50 times at 10,000. |

Speed affects erosion and transport capacity. The game still runs water and gravity in real time, so the high
settings can change the channel before the water adjusts. They don't predict a specific number of years.

When you stop, sand and mud settle where the water carried them. At high speeds, the accelerated load can
exceed the volume of the channel. The mod normally deposits up to half the water depth, or the unscaled share
of the load if larger. Slowing down right before stopping keeps this rule for sediment already in transit.

When you stop, an open river carries excess soil off the map. The mod checks for a wet path to an exit, including
current across waterfalls. In a closed basin, it uses the space in the same pool first. It reports remaining
suspended soil and skipped terrain changes separately. The game saves only the changes that reached the ground.

### Recycled soil

Springs that supply clean water forever cut every river down to gravel. With the `recycle` setting on (the default),
soil that a river carries off the map returns in the water of the springs that feed that river.

- **The river still carves first.** The spring water picks up more soil as the bed wears down. After the bed is 4 m
  under its original level, the water arrives with all the soil that the river's currents and eddies hold up.
- **Soil returns only where the current can carry it.** Any extra waits, so it doesn't pile up at a spring.
- **Piles don't keep growing.** Where the bed has risen more than about 0.5 m, the water upstream takes on only as much
  soil as that stretch can pass along. A lake can still fill to its original water level. A bed worn 8 m deep
  gets its soil anyway, so it doesn't wear down to gravel.
- **Rivers keep their own soil.** The mod traces the water from each spring every 10 seconds. Rivers that meet
  share their soil in proportion to the flow of their springs.
- **Waiting soil lasts for one visit** in solo, host, and guest play. Switching erosion off and on preserves it in memory.
  Leaving the site, changing player slots, or reloading the mod clears it, even if you reopen the same save.
  The mod ignores `.soil` files from earlier versions and leaves them intact.

Waterfalls and the last stretch before the edge of the map can still wear down to the gravel line. Lakes and ponds
keep the soil that settles in them. If you turn `recycle` off, the mod keeps collecting soil for later.

## What moves and what stays

- **Soil.** Water erodes dirt, topsoil, duff, sand, and clay. Sand erodes fastest. Native clay and clay packed
  to 90% resist about three times as much shear as loose clay.
- **Moraine.** Two-thirds washes away as fines. One-third stays behind as gravel. A 15 cm gravel cover
  protects the remaining moraine.
- **Hard and valuable material.** Rock, gravel, ore, quartz, asphalt, concrete, ice, and snow stay in place.
  The mod checks stock material names even if a custom map changes their strength or price. It also protects
  material whose price exceeds 100.
- **Sediment.** Sand moves more slowly near the bed and tends to build bars. Silt and clay travel farther
  and settle as dirt. When space permits, mixed deposits keep both materials in separate layers. A thin sheet
  of pure mud stays mud even next to a thick sandbar. The game can move these materials by gravity.
- **Roads.** Packing to 90% slows erosion to a tenth of the normal rate. Packed ground in the map's original
  riverbeds wears at full speed. A causeway over 10 cm higher than the original bed still gets the benefit of
  packing. Use gravel to protect a ford at bed level.
- **Shorelines.** Scour follows the submerged columns. A current undercuts the part of the bank it touches.
  The cut tapers inland. As a lake drains, a thin deposit follows the slope that was underwater before the
  last trickle receded. If a column rejects a deposit, the load spreads into connected water. It tapers with
  distance and stays submerged.
- **Map edges.** Water can leave through open edges where the last column slopes outward. Erosion near
  the exit follows the upstream grade, with a limit of 10% over the last eight flow cells.
- **Falls.** A sudden drop over 30 cm can scour a pool at its foot and wear the step back upstream. The
  added scour weakens as the pool approaches an estimated equilibrium depth.
- **Drops under water.** Behind a drowned ridge or cliff, the bed right at the foot lies in slack water. The current
  lands about six drop heights downstream and digs a pool there. The face itself wears back upstream.
- **Rapids that end in a pool.** Fast, shallow water that runs into deep water makes a hydraulic jump, which stirs up
  the bed under it.
- **Bends.** The current corkscrews. It digs along the outer bank and builds a sandbar along the inner one. The tighter
  the bend, the stronger the effect.
- **Boulders, pillars, and wall ends.** Water that runs into an obstacle dives and digs a pit at its foot. How deep the
  pit gets depends on the width of the obstacle and on the current.
- **Corners and places where rivers meet.** Fast water that passes slow water rolls up into eddies that scour the bed
  along the seam.
- **Ripples and dunes.** The current piles loose sand into ripples and dunes, which slow the water. Fast water planes
  them off again. They change the drag, but they're too small to show in the terrain.

## The gravel line

Every map gets a gravel line 10 m under its original surface. Water never cuts deeper than that line. When a cut reaches
it, up to 30 cm of the soil under the line becomes gravel, so the bed looks like gravel and stays put. Where the game's
ground is only 10 m thick, the gravel fills the last 30 cm. The gravel replaces only soil. Ore and other
protected material keep every centimeter.

Gravel, rock, and ore that are closer to the surface stop a cut sooner, and so does the gravel that moraine leaves
behind. Many riverbeds come covered in gravel, so they stay where they are.

Up to version 0.2.4, the line was 0.3 m under original rivers and 1 m under everything else. Water cuts through the
gravel beds that those versions left.

The map file supplies the original surface and rivers. The gravel line follows that surface even if someone
has dug channels or moved water. The mod saves the original river mask next to the ground copy. Version 0.7.0
recalculates older masks once in the background with the new flow model.

## How the model works

With `gpu = 1` (the default), CUDA computes flow and sediment transport at 25 cm. Each flow cell
corresponds to one terrain column. A CPU worker handles bed changes. The GPU processes up to
eight substeps per batch on a low-priority stream so rendering can run between batches.
The game supplies a depth survey every 2 game seconds. In deep water
the solver moves the upper 4 m and includes the whole water column in the pressure head. Currents carry
momentum around turns using a [staggered grid](https://www.mdpi.com/2311-5521/5/3/149). Manning friction
uses both velocity components, so rotating a straight river doesn't change the drag.

The model computes a separate erosion threshold for each exposed soil. The [wetted bank face](https://www.hec.usace.army.mil/software/hec-ras/documentation/HEC-RAS_BSTEM_Technical_Reference%26Users_Manual.pdf#page=31)
sets the area subject to lateral erosion. The force on the bed follows the square of the current's speed. The next
section describes what turbulence adds to it. All faces draw from the same soil supply. Vertical scour per bed
update is limited to 5% of local water depth, following the approach of the [Delft3D-FLOW DzMax parameter](https://content.oss.deltares.nl/delft3d4/Delft3D-FLOW_User_Manual.pdf#page=397).
Water can respond to the new channel before the next cut.

Sand settles at 3 cm/s and the combined mud class at 1 mm/s. The rate depends on the concentration in excess
of what the current can carry. In still water, the suspended fraction after time `t` is
`exp(-settlingSpeed * t / depth)`. The model uses a simplified [settling flux](https://www.hec.usace.army.mil/confluence/rasdocs/d2sd/ras2dsedtr/6.1/model-description/deposition).

The model represents mobile sand as 0.25 mm quartz grains. The [Rouse number](https://www.hec.usace.army.mil/confluence/rasdocs/rassed1d/1d-sediment-transport-technical-reference-manual/bed-change/rouse-diffusion-method)
compares the settling speed with turbulent mixing. The [HEC-RAS 2D sediment manual](https://www.hec.usace.army.mil/software/hec-ras/documentation/HEC-RAS%202D%20Sediment%20Technical%20Reference%20Manual-v6.4.1.pdf#page=36)
describes the Greimann suspended fraction, van Rijn-Wu bed speed and Soulsby-Whitehouse threshold for loose
grains. The mod uses the modeled bed stress as an estimate of the stress on grains. It combines travel times
near the bed and in suspension. The [horizontal diffusion coefficient](https://www.hec.usace.army.mil/confluence/rasdocs/d2sd/ras2dsedtr/6.0/model-description/total-load-transport-equation/horizontal-diffusion-coefficients)
uses half the shared water depth times shear velocity, with an allowance for mixing from the numerical scheme.
Only the suspended share of sand mixes sideways with the water. When a current runs diagonally, part of
the load can cross two connected faces in a single flow step. This keeps the grid from spreading a plume
too far sideways. The effect is strongest in straight diagonal streams. Some extra spreading remains
between the eight grid directions.

Set `gpu = 0` before starting erosion to use the 1 m CPU solver. The mod also uses it if CUDA
can't start or the map exceeds the memory budget. If CUDA fails during a run, the CPU continues
at 25 cm to preserve the water and sediment. Check `modloader.log` for the active solver.
Changing resolution leaves existing terrain intact, including patterns from previous runs.

Only the 1 m path converts the mean change in each flow cell to a profile on the game's 25 cm columns.
It adapts [piecewise parabolic reconstruction](https://mom6.readthedocs.io/en/main/PPM.html) to preserve volume
and match adjacent profiles. It follows sloping beds and blends the sand share across cell edges. When you stop,
it places deposits in passes of up to 12 cm on average, with a 15 cm maximum per column per pass.

If a player's edit exposes rock before a cut arrives, the mod subtracts the canceled load from the water or
estimated export. The log compares the volume cut with the sum of deposited, suspended, exported, and
pending soil. For this comparison, pending soil counts unwritten fills minus unwritten cuts.

### Turbulence, bends, and sand waves

The flow solver knows only the mean current over the depth. The following parts add what the mean hides. Each one follows
published measurements or the equations of an established model:

- **Gusts.** The force on the bed swings around its mean, so erosion starts at about half of the soil's threshold. The
  curve comes from
  [van Prooijen and Winterwerp (2010)](https://repository.tudelft.nl/file/File_ef137a2e-2952-4b8d-91aa-a921540c6380).
- **Drops under water.** The current leaves the bed where the drop is steeper than about
  [10 to 17 degrees](https://esurf.copernicus.org/articles/11/575/2023/esurf-11-575-2023.pdf). The mean force behind the
  drop follows [measurements behind a step](https://tmbwg.github.io/turbmodels/Backstep_validation/cf.exp.dat). The
  [Scour Manual](https://open.rijkswaterstaat.nl/publish/pages/100681/157326_001.pdf) (equation 3.6) gives the
  turbulence and how it fades.
- **Hydraulic jumps.** 7% of the head that the jump loses becomes turbulence at the bed. That matches the near-bed
  measurements of Liu, Rajaratnam, and Zhu (2004), as [replotted in a later paper](https://arxiv.org/abs/2605.05585).
- **Seams.** The eddies between fast and slow water grow with the square of the difference in speed. Their strength at
  the bed comes from the simulations of
  [Cheng and Constantinescu (2021)](https://doi.org/10.1017/jfm.2021.254). Friction on the bed stops the eddies of a
  weak seam.
- **Bends.** The corkscrew uses the secondary flow equations of the
  [Delft3D-FLOW manual](https://content.oss.deltares.nl/delft3d4/Delft3D-FLOW_User_Manual.pdf), section 9.6. It slants
  the force at the bed inward and carries fast water outward. Sand on a side slope rolls downhill by the formula of
  Talmon and others (1995), which limits how steep the bar gets.
- **Obstacles.** The extra force and the depth of the pit follow the pier equations 7.39 and 7.1 in
  [HEC-18](https://web.archive.org/web/2020id_/https://www.fhwa.dot.gov/engineering/hydraulics/pubs/hif12003.pdf), fifth edition.
- **Ripples and dunes.** Their height comes from
  [van Rijn (2007)](https://www.coastalwiki.org/traits/Bedforms_and_roughness). The roughness that they add matches the
  Manning values that the
  [USGS](https://www.scdot.org/business/technicalPDFs/hydraulic/FHWA%20%20Version%20of%20WSP%202339.pdf) gives for sand
  channels.
- **Walls.** Friction on the banks slows the water in a narrow slot, as Manning's hydraulic radius does.

Turbulence also lifts more soil into the water, up to 20% of the water's volume at the normal carrying capacity.

### Soil mechanics at 25 cm

The CPU worker moves soil downhill after each flow calculation. Gravity can move an unstable
slope in still water. Where a current mobilizes grains, some material rolls downhill even on
gentler slopes. Neighboring columns share the space available in the water. The worker
subtracts each transfer from its source and adds the same volume and sand fraction at the toe.
A coating thinner than 1 cm can slide with its substrate. The coating moves first.

The mod estimates saturation from water on the bed and against the bank. Active soil wets
with a 10-second time constant and drains with a 90-second time constant in simulation time.
Saturation reduces friction and cohesive strength. Exposed tips have less lateral support.
Packed or clay-rich soil resists failure more than loose deposits. After the toe wets, a
connected wedge up to three columns (75 cm) inland can slide into the same wet channel.
A gap, locked column or resistant layer interrupts that path. If the tip dries before a
planned cut arrives, the writer checks the surrounding water again. A loss of contact
can retry on the next flow update. Locked ground and rejected edits retain their safeguards.

### Limits

These are approximate rules for a height field. The mod uses soil erosion thresholds as a
proxy for cohesion. It doesn't solve groundwater flow, track overhangs, or persist moisture
when you stop erosion. It limits downhill movement to 25 cm per source per update.
The game handles larger bank failures and the visible water.
The mod estimates currents, groups different grain sizes together, and speeds up bed change for play. A stream
narrower than a flow cell has less detail in its velocity than in its shoreline. Each terrain column holds
four layers. If sand and dirt already occupy the top two slots of a full column, both strata can grow in place.
Where only one material fits, a deposit can take the surface soil's material. The mod has
no field calibration for individual maps. In [measurements](https://www.engr.psu.edu/ce/hydro/hill/publications/jhe_06.pdf),
the mean force under a hydraulic jump's roller nearly vanishes, but not in the mod. The pit in front of a pillar reaches
about half the depth that HEC-18 gives at speed 200, and a quarter at speed 20. HEC-18 gives an upper bound for bridge
design.
Stopping forces settling and estimates the excess export from open rivers.
Recycled soil is a rule for play. It stands in for the hills upstream of the map.

## Co-op

Run it on one game in a session, as the host or as a guest.

The game sends up to 222 changed columns per player ten times a second. The mod limits its outstanding changes
to one send and reserves space separately in each player's queue. It gives digging priority during bursts.
If the connection can't keep up, the usual 2 cm write threshold rises to 10 cm, and the blocks that have waited
the longest go first. The river then wears down along its whole length, but slower than in a solo game. The mod pauses writes during
a disconnect. An empty send queue confirms that the game sent the changes. It can't confirm a remote save.

Every 30 seconds, `modloader.log` shows the columns sent, the longest queue, and any blocks that the game dropped.
In an earlier live test, the host sent a returning guest the eroded terrain. Whether those changes survive a
host save and reload still needs a test.

## Developer check

Add `self test = 1` to `mod_configs\rak_erosion.ini` to start erosion 10 seconds into each solo site. When the
original ground is ready, the log compares it with the live ground, digs a test patch, checks that the rebuild ignores
the dig, and restores the patch. Remove the line afterward.

## Build and test

Install Visual Studio 2022 or later with the **Desktop development with C++** workload. From the repository root in
PowerShell, build the DLL:

```powershell
.\build.bat
```

Build the DLL and run the tests:

```powershell
.\build.bat test
```

The build uses the CUDA toolkit at `CUDA_PATH` when available. It targets `sm_86` and links
the static runtime. The CUDA tests require a compatible GPU and driver. They compare CPU and
GPU flow, flood expansion, and recovery after a simulated failure. Set `EROSION_CPU=1` for a
CPU-only build. Both builds test repeated cuts and deposits on a sloping 25 cm bed.

The tests cover bank saturation and drainage,
gravity in still water, downhill transport, protected wedges, thin and mixed deposits, a diagonal
sandbar, drying shorelines, sediment conservation, a dam break in four directions, flow along five bearings,
momentum transport, plume width at six angles, grain sorting, settling rates, simultaneous cuts and fills at
the gravel line, speed changes, blocked writes, and soil that returns to the springs. The `eddies` test compares gusts,
sand roughness, a narrow slot, a drowned drop, a hydraulic jump, a pillar, and two mirrored bends with published values.
It also checks that a straight river stays wide, that eddies never create soil, and that the number of threads doesn't
change the result. A 512 by 512 column fixture runs the mod and its threads for 20 simulated minutes in solo, guest, and host modes. Separate runs
cover three minutes at speed 10,000, an obstructed outlet, sediment isolation across visits in all three modes, and the last co-op
send. The co-op tests compare the players' terrain byte for byte.

## Third-party code

The `third_party/veil-sdk` folder contains headers from [Dirt Town Mod Loader](https://github.com/veilednet/DirtTownModLoader), under the MIT license
in that folder.
