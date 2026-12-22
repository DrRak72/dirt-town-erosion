# RakErosion

A client-side erosion mod for Dirt Town. Rivers wear away soft ground and drop it downstream, while rock, gravel, and ore stay put. It works on any map, Workshop maps included, because it reads the ground, water, and materials from the map itself.

**This mod changes the terrain in your save.** Back up the save before you try it.

Version 0.8.0 passes the offline tests on an RTX 3080 Ti, but I haven't run it in a live game, and that includes how it handles soil between two saves. I also haven't tried the DirectCompute solver on an AMD or Intel GPU.

## What you need

- Dirt Town, Steam build `27535554` (game ID `8bc760ee0dcf`). The mod stays inactive on any other build.
- [Dirt Town Mod Loader](https://github.com/veilednet/DirtTownModLoader/releases) 4.1.0 or later, which supports that build. I developed the mod on 4.0.6 with a patch for the build and haven't tested it on 4.1.
- A CPU with AVX2.
- Optional: a GPU for the 25 cm solver. It needs Direct3D 11 (feature level 11.0) and double precision. Without one you get the 1 m CPU solver. If you build with the CUDA toolkit, NVIDIA cards from the RTX 30 series or later use CUDA instead.

## Install

There's no prebuilt DLL here, so you have to build it first.

1. [Build the mod](#build-and-test).
2. Close the game.
3. Make a `rak_erosion` folder in the `mods` folder next to `dirttown.exe`.
4. Copy `mod\mod.toml` and `mod\rak_erosion.dll` into it.

## Start and stop it

Load a site and press **Control+F1**. Erosion starts off on every site, so you have to do this each time.

A bottom-centre HUD card shows progress while the mod checks the map, prepares the ground, surveys water and estimates currents. Percentages refer to the displayed operation. A large site can take several minutes to prepare. Erosion starts when the card clears and the running notification appears. When you switch erosion off, the card stays visible through the last simulation step, soil settlement and any final co-op sends. It shows pending volume and an approximate column count during settlement. Stay on the site until the completion message appears.

The first visit caches original heights in `mod_configs\rak_erosion`. Later visits check 16 sample blocks in parallel and reuse a matching cache. Existing GROUND01 files still work. In Mod Settings, `builders = 0` automatically chooses up to eight background readers. Use 1 to 8 to limit concurrent work if initialization competes with the game. This setting takes effect the next time erosion starts. It has no effect on frame rate during active erosion.

For an offline check, run `build\site.exe startup` after building the tests. This uses a simulated map with artificial per-block delay to compare cold and cached starts and exercise immediate teardown. These timings do not estimate loading time on a real site.

Press **Control+F1** again to stop, then **stay on the site until the mod says it has finished**. It writes the largest changes first and waits for its co-op queue to drain. If you leave early, you lose whatever it hasn't written. The game saves the changes that did reach the ground. If you change your mind while it's settling, press the key again to resume.

The river drops while the soil settles, so the ground can refuse a change that was meant for a bank that's now dry. The mod tries those twice, 10 seconds apart, and then ends. Start erosion again to reuse the waiting soil.

### Speed

The key and the speed are in `mod_configs\rak_erosion.ini`. You can also install [Mod Settings](https://github.com/DrRak72/dirt-town-mod-settings), press **Control+Insert** in a match, and pick **RakErosion**.

| Speed | What you get |
| --- | --- |
| 1 | An estimate of real field rates. This is the closest to natural time. |
| 20 (default) | Beds and banks change faster, but sand and mud still settle at their usual rates. |
| 200 | The top of the normal carrying capacity. |
| 201 to 10,000 | Time lapse. Each grain counts for more soil as you go up, 50 times as much at 10,000. |

Speed changes how much the water erodes and how much it can carry. The game still runs water and gravity in real time, so at high speeds the channel can change before the water catches up. Don't read the number as years.

### What happens when you stop

Sand and mud settle wherever the water has carried them. At high speeds the water can be holding more than the channel has room for, so the mod normally deposits up to half the water depth, or the unscaled share of the load if that's larger. Slowing down right before you stop doesn't change that for soil that's already in the water.

In an open river, the excess goes off the map. The mod checks that there's a wet path to an exit, and current over a waterfall counts. In a closed basin, it uses up the space in the same pool first. It reports leftover suspended soil and skipped terrain changes separately.

## Recycled soil

Springs that put out clean water forever cut every river down to gravel. So with `recycle` on (the default), soil that a river carries off the map comes back in the water of the springs that feed that river.

The river still carves first. Spring water picks up more soil as the bed wears down, and once the bed is 4 m under its original level, the water arrives with all the soil that the river's currents and eddies hold up. Soil comes back only where the current can carry it. The rest waits, so it doesn't pile up at a spring.

Piles don't keep growing either. Where the bed has risen more than about 0.5 m, the water upstream takes on only as much soil as that stretch can pass along. A lake can still fill to its original water level. A bed worn 8 m deep gets its soil anyway, so it doesn't wear down to gravel.

Each river keeps its own soil. The mod traces the water from every spring every 10 seconds, and rivers that meet split their soil by how much their springs flow.

Waiting soil lasts for one visit, whether you're solo, hosting, or a guest. You can switch erosion off and on without losing it. Leaving the site, changing player slots, or reloading the mod clears it, even if you reopen the same save. If you have `.soil` files from an earlier version, the mod ignores them and leaves them alone.

Waterfalls and the last stretch before the map edge can still wear down to the gravel line, and lakes and ponds keep the soil that settles in them. If you turn `recycle` off, the mod keeps collecting soil for later.

## What erodes and what doesn't

Dirt, topsoil, duff, sand, and clay all erode, sand fastest. Native clay and clay packed to 90% resist about three times as much shear as loose clay. Two-thirds of moraine washes away as fines and the other third stays behind as gravel. Once that gravel is 15 cm thick, it protects the moraine that's left.

Rock, gravel, ore, quartz, asphalt, concrete, ice, and snow stay in place. The mod checks for the stock material names, so this holds even if a custom map changes their strength or price. Anything with a price over 100 is protected too.

Sand moves more slowly near the bed and tends to build bars. Silt and clay travel farther and settle as dirt. When there's room, a mixed deposit keeps the two in separate layers, and a thin sheet of pure mud stays mud even next to a thick sandbar. The game can still move all of this by gravity.

For roads, packing to 90% slows erosion to a tenth of the normal rate. The exception is the map's original riverbeds, where packed ground wears at full speed. A causeway more than 10 cm above the original bed still gets the benefit of packing. For a ford at bed level, use gravel.

### What the water does

- A current undercuts the part of the bank that it touches, and the cut tapers inland. As a lake drains, a thin deposit follows the slope that was underwater before the last trickle receded.
- A sudden drop over 30 cm can dig a pool at its foot and wear the step back upstream. The digging weakens as the pool gets close to an estimated equilibrium depth.
- Behind a drowned ridge or cliff, the bed right at the foot is in slack water. The current lands about six drop heights downstream and digs a pool there instead, and the face wears back upstream.
- Rapids that run into deep water make a hydraulic jump, which stirs up the bed under it.
- In a bend the current corkscrews. It digs along the outer bank and builds a sandbar along the inner one, more so in tighter bends.
- Water that runs into a boulder, a pillar, or the end of a wall dives and digs a pit at its foot. How deep depends on how wide the obstacle is and on the current.
- Fast water that passes slow water, at corners and where rivers meet, rolls up into eddies that scour the bed along the seam.
- Loose sand piles into ripples and dunes, which slow the water until fast water planes them off. They change the drag, but they're too small to show in the terrain.

If a column rejects a deposit, the load spreads into connected water. It tapers with distance and stays submerged.

Water can leave through open map edges where the last column slopes outward. Erosion near the exit follows the upstream grade, up to 10% over the last eight flow cells.

## The gravel line

Water never cuts more than 10 m below a map's original surface. When a cut gets that deep, up to 30 cm of the soil under the line becomes gravel, so the bed looks like gravel and stays put. (Where the game's ground is only 10 m thick, the gravel fills the last 30 cm.) It replaces only soil. Ore and other protected material keep every centimeter.

Gravel, rock, or ore closer to the surface stops a cut sooner, and so does the gravel that moraine leaves behind. Many riverbeds come covered in gravel, so they stay where they are.

The original surface and rivers come from the map file, so the line stays where it is even if someone has dug channels or moved water. The mod saves the original river mask next to the ground copy. If yours is from before 0.7.0, the mod recalculates it once in the background.

Up to 0.2.4, the line was 0.3 m under original rivers and 1 m under everything else. Water cuts through the gravel beds that those versions left.

## Co-op

Run it on one game in the session, either the host's or a guest's.

The game sends up to 222 changed columns per player ten times a second. The mod limits its outstanding changes to one send, reserves space in each player's queue, and lets digging go first during bursts. If the connection can't keep up, the 2 cm write threshold rises to 10 cm and the blocks that have waited the longest go first. The river still wears down along its whole length, just slower than in solo. Writes pause during a disconnect.

An empty send queue means that the game sent the changes. It doesn't mean that the other game saved them. Every 30 seconds, `modloader.log` shows the columns sent, the longest queue, and any blocks that the game dropped.

In an earlier live test, the host sent a returning guest the eroded terrain. I haven't tested whether those changes survive a host save and reload.

## Build and test

You need Visual Studio 2022 or later with the **Desktop development with C++** workload. From the repository root in PowerShell, build the DLL:

```powershell
.\build.bat
```

To build it and run the tests:

```powershell
.\build.bat test
```

The build compiles the DirectCompute shaders with `fxc` from the Windows SDK. If you have the CUDA toolkit, the build finds it through `CUDA_PATH`, adds the CUDA solver for `sm_86`, and links the static runtime. Set `EROSION_DIRECT_ONLY=1` to leave out CUDA, or `EROSION_CPU=1` to leave out both GPU solvers. It all ends up in the DLL, so players don't need a shader compiler or a CUDA installation.

The GPU tests need a compatible GPU and driver. They run each GPU solver in the build and compare it with the CPU, including flood expansion and recovery after a simulated failure. The other tests cover:

- A dam break in four directions, flow along five bearings, momentum transport, and plume width at six angles.
- Sediment conservation, grain sorting, settling rates, saturation and drainage, downhill transport, gravity in still water, protected wedges, and thin or mixed deposits.
- Awkward cases, such as drying shorelines, a diagonal sandbar, repeated cuts and deposits on a sloping 25 cm bed, cuts and fills at the gravel line at the same time, speed changes, blocked writes, and soil that returns to the springs.

The `eddies` test compares gusts, sand roughness, a narrow slot, a drowned drop, a hydraulic jump, a pillar, and two mirrored bends with published values. It also checks that a straight river stays wide, that eddies never create soil, and that the number of threads doesn't change the result.

There's also a 512 by 512 column site that runs the mod and its threads for 20 simulated minutes as solo, guest, and host. Separate runs cover three minutes at speed 10,000, an obstructed outlet, soil staying separate between visits in all three modes, and the last co-op send. The co-op tests compare the players' terrain byte for byte.

If your computer can run both GPU solvers, you can time them against each other:

```powershell
.\build.bat compare
```

This runs the same 512 by 512 channel through CUDA and DirectCompute for seven 2-second intervals and alternates which one goes first. The first interval is a warmup, and the result is the median of the other six. The time includes transfers, tile preparation, flow, stress, and turbulence, but not rendering or terrain writes. It fails if any bit of the two results differs. A match on one GPU doesn't guarantee the same rounding on other drivers. To use recordings of Valley instead of the channel, add one or two absolute paths. The file format is in `tests/compare.cpp`.

To check it in the real game, add `self test = 1` to `mod_configs\rak_erosion.ini`. Erosion then starts 10 seconds into each solo site. When the original ground is ready, the mod logs how it compares with the live ground, digs a test patch, checks that the rebuild ignores the dig, and restores the patch. Remove the line when you're done.

## How it works

This part is for anyone who wants to know where the numbers come from. You don't need it to play.

There are three solvers. With `gpu = 1` (the default), the mod tries CUDA first, then DirectCompute on the default Windows graphics adapter. Both compute flow and sediment transport at 25 cm, one flow cell per terrain column, and a CPU worker handles bed changes. The GPU runs up to eight substeps per batch and yields after long batches so that the game can render.

### DirectCompute pacing and profiling

The local Radeon build keeps all 25 cm substeps and checks the flood front at the same intervals as before. It divides long batches into smaller submissions to leave time for rendering. The `gpu budget` setting takes effect on the next physics advance. With the default of 0, the mod aims for 30 FPS by adjusting the budget between 20% and 50% using recent frame times. If frame callbacks are unavailable it uses 35%. Values from 10 to 100 select a fixed target percentage during flow computation. Values from 1 to 9 round up to 10. Set 100 for unrestricted submissions. This is a soft target. Other work, driver scheduling and the cost of a single step can limit frame rate.

Pacing can lengthen current estimation and slow erosion relative to the game. The worker keeps all scheduled DirectCompute updates while running, even if it falls behind. Each advance uses the latest available game survey, so changing the schedule can affect the terrain over time. Turning off erosion interrupts pacing waits and lets the current advance finish before the remaining soil is placed.

Within a batch the worker submits short bursts using the previous GPU timings to space them. It reads flags once per batch of up to eight substeps, before expanding the flood front. This keeps the original expansion order. A batch that needs no expansion reads only the error flag and dry tile count. The log shows flag readbacks and the size of the input planes reused from device memory. Reuse requires an exact match of the packed data, including after edits, reordering and allocation changes. The worker still downloads the seven output planes for CPU terrain and turbulence calculations.

DirectCompute skips empty 8 by 8 tiles until water reaches a shared face. A tile with a source, imposed level, pending water correction, residual flow or sediment stays active. The solver checks for newly wet edges every substep. Once awake, a tile stays active until the next advance. The log samples the skipped fraction at the end of each batch.

Dry cells keep their normal chance to receive incoming flow. The shader skips momentum where neither face can pass the existing depth threshold. The CPU clears shallow runs of eight cells together during turbulence and computes their wet neighbors in the original order. While settling soil, the mod writes changed columns in row order, updates the column estimate on each pass and refreshes the full inventory once per simulated second and at completion.

The log reports GPU timestamp coverage, setup, compute and longest compute burst for the last completed advance. Only valid query samples contribute to GPU timings. Wall timings include CPU preparation, packing, submission and waits, intentional pauses, download, stress and turbulence. Pacing waits can overlap GPU execution. GPU durations overlap wall times. Timing queries are optional and the pacing controller uses wall time when unavailable.

For a reproducible synthetic load, build `tests/valley.cpp` with the same flags and DirectCompute object as `tests/gpu.cpp`. Run `valley.exe reference.bin 100 3` and `valley.exe paced.bin 35 3` and compare the files byte for byte. Each run writes about 284 MB. The large case matches the 14,872 active blocks observed on Valley and uses generated terrain. Two smaller cases check flood expansion and buffer reuse. The files include timestep, cumulative step count and 24 water, sediment and turbulence fields after each advance. No saves or game assets are required.

### Solver details

The two GPU solvers share their equations in `src/flow.inl`, and they're written to round the same way. Both use explicit fused products and the same cube root for spillways, and both flush subnormal single-precision values to zero. The shader also corrects the rounding of division and square roots. DirectCompute needs double precision only for the sediment that leaves the map.

With `gpu = 0`, the mod uses the 1 m CPU solver. Set it before you start erosion. The mod also uses that solver if neither GPU solver starts or the original map is over the host memory budget. If the GPU fails during a run, the CPU continues at 25 cm to keep the water and sediment. `modloader.log` says which solver is active. Changing resolution leaves the existing terrain alone, and that includes any patterns from earlier runs.

### Flow

The game supplies a depth survey every 2 game seconds. In deep water, the solver moves the upper 4 m and counts the whole water column in the pressure head. Currents carry momentum around turns on a [staggered grid](https://www.mdpi.com/2311-5521/5/3/149). Manning friction uses both velocity components, so rotating a straight river doesn't change the drag.

### Erosion and settling

Each exposed soil gets its own erosion threshold. The force on the bed follows the square of the current's speed, plus what turbulence adds. The [wetted bank face](https://www.hec.usace.army.mil/software/hec-ras/documentation/HEC-RAS_BSTEM_Technical_Reference%26Users_Manual.pdf#page=31) sets how much area can erode sideways, and all faces draw from the same soil. Each bed update can scour down by at most 5% of the local water depth, which follows the [Delft3D-FLOW DzMax parameter](https://content.oss.deltares.nl/delft3d4/Delft3D-FLOW_User_Manual.pdf#page=397). The water can respond to the new channel before the next cut.

Sand settles at 3 cm/s, and silt and clay settle together at 1 mm/s. The rate depends on how much more the water is carrying than the current can hold. In still water, the fraction still suspended after time `t` is `exp(-settlingSpeed * t / depth)`. The model uses a simplified [settling flux](https://www.hec.usace.army.mil/confluence/rasdocs/d2sd/ras2dsedtr/6.1/model-description/deposition).

Mobile sand is 0.25 mm quartz grains. The [Rouse number](https://www.hec.usace.army.mil/confluence/rasdocs/rassed1d/1d-sediment-transport-technical-reference-manual/bed-change/rouse-diffusion-method) compares their settling speed with turbulent mixing. The Greimann suspended fraction, van Rijn-Wu bed speed, and Soulsby-Whitehouse threshold for loose grains are all in the [HEC-RAS 2D sediment manual](https://www.hec.usace.army.mil/software/hec-ras/documentation/HEC-RAS%202D%20Sediment%20Technical%20Reference%20Manual-v6.4.1.pdf#page=36). The mod uses its bed stress as an estimate of the stress on grains, and it combines travel times near the bed and in suspension.

Only the suspended share of the sand mixes sideways with the water. The [horizontal diffusion coefficient](https://www.hec.usace.army.mil/confluence/rasdocs/d2sd/ras2dsedtr/6.0/model-description/total-load-transport-equation/horizontal-diffusion-coefficients) is half the shared water depth times shear velocity, with an allowance for the mixing that the numerical scheme adds. When a current runs diagonally, part of the load can cross two connected faces in one flow step. Otherwise the grid would spread a plume too far sideways, mostly in straight diagonal streams. Some extra spreading remains between the eight grid directions.

The 1 m solver has one more step, because it has to turn the mean change in each flow cell into a profile on the game's 25 cm columns. It adapts [piecewise parabolic reconstruction](https://mom6.readthedocs.io/en/main/PPM.html) to preserve volume and match adjacent profiles, follows sloping beds, and blends the sand share across cell edges. When you stop, it places deposits in passes of up to 12 cm on average, with a 15 cm maximum per column per pass.

If a player's edit exposes rock before a cut arrives, the mod subtracts the canceled load from the water or the estimated export. The log compares the volume cut with everything deposited, suspended, exported, and pending. Pending here means unwritten fills minus unwritten cuts.

### Turbulence, bends, and sand waves

The flow solver knows only the mean current over the depth, so the mod adds what the mean hides. Each piece follows published measurements or the equations of an established model.

- The force on the bed swings around its mean, so erosion starts at about half of the soil's threshold. The curve comes from [van Prooijen and Winterwerp (2010)](https://repository.tudelft.nl/file/File_ef137a2e-2952-4b8d-91aa-a921540c6380).
- At an underwater drop, the current leaves the bed where the drop is steeper than about [10 to 17 degrees](https://esurf.copernicus.org/articles/11/575/2023/esurf-11-575-2023.pdf). The mean force behind it follows [measurements behind a step](https://tmbwg.github.io/turbmodels/Backstep_validation/cf.exp.dat). Equation 3.6 in the [Scour Manual](https://open.rijkswaterstaat.nl/publish/pages/100681/157326_001.pdf) gives the turbulence and how it fades.
- A hydraulic jump turns 7% of the head that it loses into turbulence at the bed. That matches the near-bed measurements of Liu, Rajaratnam, and Zhu (2004), as [replotted in a later paper](https://arxiv.org/abs/2605.05585).
- Eddies between fast and slow water grow with the square of the difference in speed. Their strength at the bed comes from the simulations of [Cheng and Constantinescu (2021)](https://doi.org/10.1017/jfm.2021.254). Friction on the bed stops the eddies of a weak seam.
- Bends use the secondary flow equations in section 9.6 of the [Delft3D-FLOW manual](https://content.oss.deltares.nl/delft3d4/Delft3D-FLOW_User_Manual.pdf). The corkscrew slants the force at the bed inward and carries fast water outward. Sand on a side slope rolls downhill by the formula of Talmon and others (1995), which limits how steep the bar gets.
- For obstacles, the extra force and the depth of the pit follow pier equations 7.39 and 7.1 in [HEC-18](https://web.archive.org/web/2020id_/https://www.fhwa.dot.gov/engineering/hydraulics/pubs/hif12003.pdf), fifth edition.
- The height of ripples and dunes comes from [van Rijn (2007)](https://www.coastalwiki.org/traits/Bedforms_and_roughness). The roughness that they add matches the Manning values that the [USGS](https://www.scdot.org/business/technicalPDFs/hydraulic/FHWA%20%20Version%20of%20WSP%202339.pdf) gives for sand channels.
- Friction on the banks slows the water in a narrow slot, as Manning's hydraulic radius does.

Turbulence also lifts more soil into the water, up to 20% of the water's volume at the normal carrying capacity.

### Slopes and banks

After each flow calculation, the CPU worker moves soil downhill. An unstable slope can slide even in still water, and where a current is moving grains, some of them roll downhill on gentler slopes too. Neighboring columns share the space available in the water. Whatever leaves one column arrives at the toe with the same volume and sand fraction. A coating thinner than 1 cm can slide with the soil under it, and the coating goes first.

Wet soil is weaker. The mod estimates saturation from the water on the bed and against the bank. Active soil wets with a 10-second time constant and drains with a 90-second one, both in simulation time. Saturation reduces friction and cohesive strength, and exposed tips have less support from the side. Packed or clay-rich soil resists failure more than loose deposits do.

After the toe wets, a connected wedge up to three columns (75 cm) inland can slide into the same wet channel. A gap, a locked column, or a resistant layer interrupts it. If the tip dries before a planned cut arrives, the mod checks the surrounding water again, and it can retry on the next flow update. Locked ground and rejected edits keep their safeguards.

### Limits

These are approximate rules for a height field, and the mod speeds up bed change for play. It isn't calibrated against field data for individual maps.

- Soil erosion thresholds stand in for cohesion. The mod doesn't solve groundwater flow or track overhangs, and it forgets moisture when you stop.
- Soil moves downhill by at most 25 cm per source per update. The game handles larger bank failures and the water that you see.
- Currents are estimates, and different grain sizes are grouped together. A stream narrower than a flow cell has less detail in its velocity than in its shoreline.
- Each terrain column holds four layers. If sand and dirt already occupy the top two slots of a full column, both can grow in place. Where only one fits, a deposit can take the surface soil's material.
- In [measurements](https://www.engr.psu.edu/ce/hydro/hill/publications/jhe_06.pdf), the mean force under a hydraulic jump's roller nearly vanishes. In the mod it doesn't.
- The pit in front of a pillar reaches about half the depth that HEC-18 gives at speed 200, and a quarter at speed 20. HEC-18 is an upper bound for bridge design.
- Stopping forces the soil to settle, and the excess that leaves an open river is an estimate.
- Recycled soil is a rule for play. It stands in for the hills upstream of the map.

## License

RakErosion is under the [MIT license](LICENSE). The headers in `third_party/veil-sdk` are from [Dirt Town Mod Loader](https://github.com/veilednet/DirtTownModLoader) and have their own MIT license in that folder.
