# RakErosion

A client-side erosion mod for Dirt Town. Rivers wear away soft ground and drop it downstream, while rock, gravel, and ore stay put. It works on any map, Workshop maps included, because it reads the ground, water, and materials from the map itself.

**This mod changes the terrain in your save.** Back up the save before you try it.

Version 0.9.0 adds a time lapse for NVIDIA cards, and makes speed a true time scale there. The graphics card computes both the water and the riverbed, so the water speeds up along with the digging. A river that ages one day at speed 100 ends up close to one that ages a day in real time. AMD, Intel, and other GPUs keep the earlier solver, which speeds up only the bed. All of them work on the map's own 25 cm columns, and the `25 cm grid` setting switches to 1 m cells. Thanks to phiresky for the [DirectCompute changes](https://github.com/DrRak72/dirt-town-erosion/pull/2) in 0.8.8, and for [earlier improvements](https://github.com/DrRak72/dirt-town-erosion/pull/1) to map preparation, progress indicators, DirectCompute, and terrain writes.

## What you need

- Dirt Town, Steam build `27535554` (game ID `8bc760ee0dcf`). The mod stays inactive on any other build.
- [Dirt Town Mod Loader](https://github.com/veilednet/DirtTownModLoader/releases) 4.1.0 or later, which supports that build. I developed the mod on 4.0.6 with a patch for the build and haven't tested it on 4.1.
- A CPU with AVX2.
- An optional GPU. The time lapse needs an NVIDIA GeForce RTX 30 series card or newer. For the 25 cm solver, DirectCompute needs Direct3D 11 (feature level 11.0) and double precision. The CUDA build tries the time lapse first, then the 25 cm solver on CUDA and on DirectCompute. Both builds can fall back to the 1 m CPU solver.

## Install

1. Download **one** ZIP from [GitHub Releases](https://github.com/DrRak72/dirt-town-erosion/releases).
   - For **NVIDIA GeForce RTX 30 series or newer**, choose `RakErosion-v<version>-cuda-win64.zip`. You need a compatible NVIDIA driver. The DLL includes the CUDA runtime, so you can skip installing the toolkit.
   - For **AMD, Intel, or other GPUs**, choose `RakErosion-v<version>-win64.zip` for DirectCompute.
2. Close the game and back up your save.
3. Extract the ZIP into the `mods` folder next to `dirttown.exe`. Check that `mods\rak_erosion` contains `mod.toml` and `rak_erosion.dll`.

If you're upgrading, replace both files. The mod uses `mod.toml` to receive frame events and show the GPU budget and builder settings.

## Start and stop it

Load a site and press **Control+F1**. Erosion starts off on every site, so you have to do this each time.

The first time on a map, the mod rebuilds the map's original ground in the background. On Valley that can take several minutes. It saves a copy in `mod_configs\rak_erosion` (about 14 MB for Valley) so later visits load faster. Then it reads the water and estimates the currents. That can take a few more minutes on a large map.

The progress card shows which stage is running and how much of that stage has finished. The mod checks up to 16 sample blocks in parallel before it reuses a saved copy. You can keep your existing terrain cache.

If the game slows down while rebuilding the map, lower `builders` in Mod Settings or `mod_configs\rak_erosion.ini`. The default, 0, chooses up to eight background workers automatically. Set it to 1 through 8 to limit the number of workers. The setting takes effect the next time you start erosion.

Press **Control+F1** again to stop, then **stay on the site until the mod says it has finished**. It writes the largest changes first and waits for its co-op queue to drain. If you leave early, you lose whatever it hasn't written. The game saves the changes that did reach the ground. If you change your mind while it's settling, press the key again to resume.

As the river drops, a dry bank can refuse a deposit and a shallow patch might take only a few millimeters at a time. The mod limits retries on those patches. It still finishes larger deposits and waits for the game to send any remaining co-op changes. You can restart erosion on the same visit to reuse the waiting soil.

### Give the game more time to render

The 25 cm solver adjusts to your frame rate automatically. The `gpu budget` setting in `mod_configs\rak_erosion.ini` or Mod Settings sets the upper limit. You can change it while erosion runs. The default is 60, and the range is 10 to 100.

The mod measures how long the game takes to draw a frame before GPU flow starts. If it hasn't measured enough frames yet, it aims for 30 fps. It starts at 40% or your limit, whichever is lower. Every half second it checks the frame rate, backs off when frames slow down, and works back up to your limit as they recover.

In the time lapse, the game's own work on the changed ground slows the frames too. There, erosion backs off only when the game falls under 30 fps. For smoother frames, lower the limit or the speed.

At 60%, the worker aims to spend at most 60% of each work and pause cycle on GPU work. This limit applies to erosion alone. If you need more room for rendering, lower the limit. Erosion can take longer, but the grid stays at 25 cm. Even a limit of 100 lets the controller back off when frames slow down.

DirectCompute reuses unchanged inputs and skips empty 8 by 8 tiles. Water reaching a tile boundary wakes its neighbor before the next substep. When the GPU budget is under 100, the worker submits each substep in two short bursts. It reads the flood boundary once per batch of up to eight substeps. It uses GPU timestamps to adjust the pauses. When timestamps are unavailable, it uses elapsed time.

Look in `mods/modloader.log` for the budget, frame times, and time spent pausing. DirectCompute also logs how many bursts returned valid timestamps, how much data stayed on the GPU, and the percentage of tiles skipped at batch ends. GPU work overlaps the worker's wait time, so don't add the two timings.

### Compare frame rates

Set `solver only = 1` in `mod_configs\rak_erosion.ini` or enable **Solver only** in Mod Settings. The setting takes effect the next time you start erosion. Check for the **Solver only** message before testing. The default is off.

In this mode, the mod surveys the map, estimates currents, and calculates erosion and deposition. Predictions stay in memory. The mod skips terrain writes, co-op edits, and the developer test dig. It leaves the visit's waiting soil alone. Press **Control+F1** again to discard the predictions without settling them. The map and river caches still work.

To compare runs, keep the camera, graphics settings, power limit, speed, and GPU budget the same. Use a copy of your save for the full run.

1. With erosion off, let the game settle for 30 seconds and record the frame rate.
2. Start with **Solver only** enabled. After startup finishes, run for 60 seconds and stop.
3. Reload the same starting save. Disable **Solver only**, start erosion, and repeat the measurement. **This run changes terrain.** Stay on the site until shutdown finishes.
4. Leave the camera in place after shutdown and measure another 30 seconds with erosion off. The game can keep updating water and loose soil after the mod stops.

Compare the `Performance` lines in `mods/modloader.log`. They report the version, mode, backend, grid spacing, average FPS, frame time, simulated seconds, columns written, and time in the terrain writer. The averages cover the running stage since startup. A zero baseline means the mod had too few frames to estimate it. The writer timing excludes the game's later work to update and draw the terrain.

The log also counts how many 32x32 terrain tiles changed. Each tile counts once per simulation tick with a successful edit, even when several 8x8 solver blocks touch it. Divide tile updates by writing ticks to see how widely the edits spread. The game schedules its own terrain rebuilds separately.

The first comparison measures the cost of surveying and simulating. The second estimates the extra cost of applying changes. The final measurement shows how much of the slowdown persists after the solver exits. Keep the runs short because the solver limits pending cuts and fills, while full erosion changes the ground and water.

### Speed

The key and the speed are in `mod_configs\rak_erosion.ini`. You can also install [Mod Settings](https://github.com/DrRak72/dirt-town-mod-settings), press **Control+Insert** in a match, and pick **RakErosion**. Speed goes from 1 to 10,000, and the default is 100.

In the time lapse, speed is how many times faster than in real time the river ages. While it runs, a card shows the river's age in days and the speed that it reaches. To hide the card, turn off `river clock`.

The following table is for 1 m cells. The 25 cm grid can't run this fast. For its speed, see the two settings after the table.

| Speed | A river day takes | How it works |
| --- | --- | --- |
| 1 | 24 hours | Real time. |
| 100 (default) | 14 minutes | The water runs 100 times faster. The physics is the same as in real time. |
| 250 | 6 minutes | The fastest speed at which only the water speeds up. |
| 1,000 | 86 seconds | The water runs 200 times faster, and each pass changes the bed 5 times as much. |
| 5,000 | 17 seconds | The water runs 500 times faster, and each pass changes the bed 10 times as much. |

On a map without springs of its own, a new river first has to dig its course. There, the bed starts at its real speed and takes the steps in the table up at river days 0.05, 0.2, and 2. This keeps the river on its course.

The graphics card, the frame rate, or the game's terrain can hold a fast river back. When that happens, the river skips time and never erosion. It ages more slowly than you asked, but it takes the same course. Maps with more water reach lower speeds: Stonefall reached about 900 and Quackistan about 230.

With the other solvers, speed changes only how fast the water erodes and how much soil it can carry. The game runs the water in real time, so at high speeds the channel can change before the water catches up. Don't read that speed as time. Above 200 the mod also lends the water extra soil, because a real river couldn't carry enough. The log leaves borrowed soil out of the amount in the water.

The `25 cm grid` and `time lapse` settings are separate, and each one applies the next time that you start erosion:

- **`25 cm grid`** is on by default, so the mod works on the map's own columns. Set `25 cm grid = 0` for 1 m cells. Banks and bars get coarser, but the grid has a 16th of the cells and takes longer steps, so a time lapse can run about 35 times faster. It also needs about 3 GB less memory. If the card can't run the time lapse at 25 cm, the mod uses 1 m.
- **`time lapse`** is on by default. Set `time lapse = 0` to speed up only the bed. At 1 m, that runs on the CPU.

At 25 cm, Valley's river reaches a speed of about 145 on an RTX 3080 Ti, even if you ask for 5,000. So a river day takes about 10 minutes, compared with 17 seconds at 1 m.

### What to expect from a map's own river

A map is a piece of a landscape, and its river has run there for thousands of years. So the time lapse starts it in balance. The bed holds against the water that the map's own springs give, and hardly anything moves. In six river days, Valley's untouched river wore away 3 m³ on 1 m cells.

To see erosion, change something:

- **Add water.** At about three times the usual flow, the bed starts to break up, and Valley's river cut 1,600 m³ in a day on 1 m cells. At 10 times the flow, it cut 10,500 m³.
- **Dig.** Soil that you uncover is fresh, so a cut through the riverbed, a new channel, or a dam wears right away.
- **Dump soil in the river.** It's loose, and the water carries it off.

Water that cuts down leaves the stones that it can't move, and they slowly cover the bed. So after a flood or a dig, the river settles into a new balance. For the rule, see [What erodes and what doesn't](#what-erodes-and-what-doesnt).

The first time that you start erosion on a map, the mod lets the map's own springs run over its original ground to find the balance. At 25 cm, that can take a minute or more. The mod saves the result in `mod_configs\rak_erosion` as a `.normal` file.

### Floods and deep cuts

The time lapse runs far ahead of the water that you see. So when you open a spring wide, the ground downstream holds until you see the flood arrive there. That goes for dry ground and for a riverbed. Until the mod knows how far the flood reaches, the rest of the map holds too, which can take several minutes at 25 cm. The mod stops waiting after about half an hour on a map 1 km wide.

A spring that holds a level gives as much water as it takes to keep that level. When the river downstream gets deeper, it can turn into a flood. To add water, raise the flow instead.

### What happens when you stop

In a time lapse, the mod writes the rest of the riverbed, and the soil in the water leaves with the water. At high speeds that takes 10 seconds or more.

With the other solvers, sand and mud settle wherever the water has carried them. Soil that the mod lent to the water at a high speed disappears first. The rest can still be more than the channel has room for, so the mod normally deposits up to half the water depth, or the unscaled share of the load if that's larger. Slowing down right before you stop doesn't change that for soil that's already in the water.

In an open river, the excess goes off the map. The mod checks that there's a wet path to an exit, and current over a waterfall counts. In a closed basin, it uses up the space in the same pool first. It reports leftover suspended soil and skipped terrain changes separately.

Each pass raises the bed by up to 12 cm on average per flow cell and up to 15 cm in any one column. These limits apply even to deposits queued before you pressed stop. The mod carries the rest over to later passes.

The progress card estimates the volume and number of column writes still in the queue. The card switches to a final check when the queue empties or less than 0.001 m³ remains.

After the water drops its load, the final message lists skipped cuts and fills if they total at least 0.05 m³. These include thin layers and changes the game refused. At 25 cm resolution the mod skips deposits of 0.5 mm or less. A patch taking less than 7.5 mm per attempt gets up to 16 attempts. A refusal counts as eight. The mod keeps the net amount of waiting soil for the rest of this visit.

## Soil from the springs

Springs that put out clean water forever cut every river as deep as it can go. A real river arrives with soil from the land upstream. With `recycle` on (the default), the springs bring soil too.

### In a time lapse

Each spring starts with as much soil as its own river holds. On a map that nobody has changed, the mod measures that while the river runs through its first two days, and then keeps the average. For another bed speed, on a map with changes, or after you switch a spring on or off, it measures on a copy of the map while your river keeps going. The copy goes through the river's first hours in slow steps, because a small stream that starts fast digs another course and holds more soil. The mod saves the result in `mod_configs\rak_erosion`, one small file for each map and bed speed, so it measures only once. For a river on the 25 cm grid, the copy uses 1 m cells, because two river days would take too long, and the result has its own file.

Some springs hold a pool at a fixed level. Those bring soil only with the water that leaves the pool, not with the waves inside it.

That alone replaces only part of what a river loses, so all the soil that leaves the map comes back too. The mod counts it for each river. After the first two river days, the springs add the missing soil, spread over about 10 river days. A river that loses more gets more back, until as much comes in as goes out.

The amounts come from the map itself, so this works on any map. A river in balance carries next to no soil, so its springs bring next to none.

The missing soil waits with your save, the same as with the other solvers. See [Soil and saves](#soil-and-saves).

### With the other solvers

Soil that a river carries off the map comes back in the water of the springs that feed that river.

The river still carves first. Spring water picks up more soil as the bed wears down, and once the bed is 4 m under its original level, the water arrives with all the soil that the river's currents and eddies hold up. Soil comes back only where the current can carry it. The rest waits, so it doesn't pile up at a spring.

Piles don't keep growing either. Where the bed has risen more than about 0.5 m, the water upstream takes on only as much soil as that stretch can pass along. A lake can still fill to its original water level. A bed worn 8 m deep gets its soil anyway, so it doesn't wear down to the depth limit.

Each river keeps its own soil. The mod traces the water from every spring every 10 seconds, and rivers that meet split their soil by how much their springs flow.

Waiting soil stays with your save. You can also switch erosion off and on without losing it. See [Soil and saves](#soil-and-saves).

Waterfalls can still wear down to the depth limit, and lakes and ponds keep the soil that settles in them. If you turn `recycle` off, the mod keeps collecting soil for later.

### Soil and saves

The soil that waits to come back, and the soil in the water, belong to the save that they left. Each time that the game writes a save while a river runs, and each time that erosion stops, the mod writes a record: how much soil waits at each spring, the ground at that moment, and how deep a time lapse has cut. The records are small `.account` files in `mod_configs\rak_erosion`. The mod never changes the game's own save files.

The game gives a save no ID that a mod can read, so the ground does that job. When you start erosion after loading a save, the mod takes the record whose riverbed is closest to yours. Then it adds up what your ground lost or gained along the river since that record. That has these results:

- A copied save gets its soil back, because its ground lost that soil too.
- After you go back to an older save, only the soil that was missing at that time comes back.
- On a map where the river hasn't run, nothing comes back, even if you eroded the same map in another save.
- Soil that players dig away from the river doesn't count. Digging in the river while it runs, between a save and its record, can count as the river's.

`modloader.log` shows the amount each time: `61606.0 m3 of soil from earlier visits waits to come back.` The mod keeps the last 100 records for each map, and older ones as long as a save needs them. If you delete a map's records, its rivers carry on without the soil from earlier visits. If you have `.soil` files from an earlier version, the mod ignores them and leaves them alone.

## What erodes and what doesn't

Dirt, topsoil, duff, sand, and clay all erode, sand fastest. Native clay and clay packed to 90% resist about three times as much shear as loose clay. Two-thirds of moraine washes away as fines and the other third stays behind as gravel. Once that gravel is 15 cm thick, it protects the moraine that's left.

In a time lapse, ground that nobody has moved is as tough as a natural streambed. Jet tests on [176 streambeds](https://www.ars.usda.gov/ARSUserFiles/60600505/TechnicalReports/NSLTechnicalReport26.pdf) found that they wear about 100 times more slowly than the freshly tilled fields that the rates for loose soil come from. Sand has no such strength. Soil that a river or a player piled on top of the original ground is loose. The other solvers use the rates for loose soil everywhere, because they only speed up the bed.

Two more rules apply to original ground in a time lapse:

- **A map's own riverbed starts in balance.** [Rivers shape their beds](https://doi.org/10.1126/science.aad3348) so that only floods move them, and not by much. So the bed under the map's own river holds against twice the force of its normal flow. In a wide river, that takes about three times the water. Where even the normal flow is strong enough to roll boulders, only rock could have lasted, so the bed of a waterfall or a cascade stays until you dig there.
- **Stones stop the cut.** While water cuts down, the stones that it can't move stay behind and [cover the bed](https://directives.nrcs.usda.gov/sites/default/files2/1712931135/7359.pdf). A stronger current moves bigger stones, so it cuts deeper before the bed holds. I assume that a tenth of the ground is stones, which adds 55 Pa of strength for each meter that the water cuts. Where you dig, this starts over. Sand has no stones.

Rock, gravel, ore, quartz, asphalt, concrete, ice, and snow stay in place. The mod checks for the stock material names, so this holds even if a custom map changes their strength or price. Anything with a price over 100 is protected too.

In a time lapse, water carries every soil as fine grains that settle where the current slows. The soil lands as dirt, or as sand where sand already lies, so a river that cuts dirt leaves dirt.

The other solvers split the soil. Sand moves more slowly near the bed and tends to build bars. Silt and clay travel farther and settle as dirt. When there's room, a mixed deposit keeps the two in separate layers, and a thin sheet of pure mud stays mud even next to a thick sandbar. The game can still move all of this by gravity.

These solvers treat ordinary dirt as 25% sand, topsoil as 20%, and clay as 5%. The rest travels as mud. Sand settles 30 times faster than mud, so you can see a lot of it even in a river that cuts through dirt. In a test with 1 m of still water and a load of ordinary dirt, the first two seconds of settling left a deposit that was about 91% sand. Most of the mud was still in the water.

To see how much sand actually reached the ground, look for `Terrain deposits` in `mods/modloader.log`. It counts successful deposits across all four layers, including soil that later washes away again.

The solver remembers the mixture while it runs. When you restart erosion or load a save, it reads the dirt and sand layers on the current site. Where the bed has risen past the original surface, those solvers count settled dirt as mud and measure the sand fraction by layer thickness. A partial cut removes both fractions in proportion. The mod checks the exposed ground again before forecasting a deeper cut.

This works from the terrain that the game saved or the host sent. It needs no save ID or separate sediment file. It can't recover the original mixture of soil that older versions already converted to sand.

The game doesn't record who placed a layer. Player fill can look like river sediment. In an excavation, the mod treats the exposed seam of bare, unpacked sand as sorted material, and dirt too if the seam is at most 50 cm thick. A thicker seam of dirt counts as native soil, because many maps have deep dirt under their topsoil. It uses the ordinary soil mixture at the original grade, where the terrain cache rounds heights to the nearest millimeter. A merged layer can hide the exact boundary between a deposit and native soil.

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

If a column rejects a deposit during shutdown, the mod looks for space through up to 16 connected wet cells. It tries nearby water first and keeps the sand and mud together. A dry divide stops the search.

Water can leave through open map edges where the last column slopes outward. Erosion near the exit follows the upstream grade, up to 10% over the last eight flow cells.

## The depth limit

Water stops cutting 3 m below a map's original surface, as if it had reached bedrock. The maps have loose soil all the way down, so without a limit a steep river digs a canyon. To change the depth, set `depth limit` to between 1 and 10 meters. The bed there shows the map's own soil. Versions up to 0.8.8 turned the bed into gravel at 10 m, and that gravel stays in your saves.

With `depth limit = 0`, there's no limit. Maps have only about 10 m of soil, so the mod lowers the bottom of the map under the river as it goes. I haven't checked how the game saves ground that lies deeper than that, so keep a copy of your save.

Two places never go below the original surface: the 4 m around each spring, and the outer 1 m of the map. A real river goes on past the edge of the map, and the bed there holds up the bed upstream. Without that, the outlet drops, and the cut works its way up the whole river. Water can still wash away what settled there.

Gravel, rock, or ore closer to the surface stops a cut sooner, and so does the gravel that moraine leaves behind. Many riverbeds come covered in gravel, so they stay where they are.

The original surface and rivers come from the map file, so the limit stays where it is even if someone has dug channels or moved water. The mod saves the original river mask next to the ground copy. If yours is from before 0.7.0, the mod recalculates it once in the background.

Up to 0.2.4, the limit was 0.3 m under original rivers and 1 m under everything else. Water cuts through the gravel beds that those versions left.

## Co-op

Run it on one game in the session, either the host's or a guest's.

The game sends up to 222 changed columns per player ten times a second. The mod limits its outstanding changes to one send, reserves space in each player's queue, and lets digging go first during bursts. If the connection can't keep up, the 2 cm write threshold rises to 10 cm and the blocks that have waited the longest go first. The river still wears down along its whole length, just slower than in solo. Writes pause during a disconnect.

An empty send queue means that the game sent the changes. It doesn't mean that the other game saved them. Every 30 seconds, `modloader.log` shows the columns sent, the longest queue, and any blocks that the game dropped.

In an earlier live test, the host sent a returning guest the eroded terrain. I haven't tested whether those changes, or the soil that waits, survive a host save and reload in the game. The tests do that with a made-up game.

## Build and test

GitHub Actions runs the CPU and site tests on Windows for pull requests and pushes to `main`. It packages the DirectCompute build, then adds CUDA using the compiler, headers, and static runtime from [NVIDIA's CUDA 12.9.0 archives](https://developer.download.nvidia.com/compute/cuda/redist/redistrib_12.9.0.json). Pushing a version tag that matches `mod.toml` runs the same checks and publishes both ZIPs and their SHA-256 checksums on GitHub Releases. Run the GPU tests locally on compatible hardware.

You need Visual Studio 2022 or later with the **Desktop development with C++** workload, including **C++ CMake tools for Windows** for its copy of Ninja. From the repository root in PowerShell, build the DLL:

```powershell
.\build.bat
```

To build it and run the tests:

```powershell
.\build.bat test
```

A test runs again only after something it uses has changed. To run one test, name it, as in `.\build.bat transport`. To run them all from scratch, delete the `build` folder first. The first build can spend a minute setting up the compiler, and later builds reuse that setup from `build\msvc.bat`.

The build compiles the DirectCompute shaders with `fxc` from the Windows SDK. If you have the CUDA toolkit, the build finds it through `CUDA_PATH`, adds the CUDA solvers for `sm_86`, and links the static runtime. Set `EROSION_DIRECT_ONLY=1` to leave out CUDA, or `EROSION_CPU=1` to leave out both GPU solvers. It all ends up in the DLL, so players don't need a shader compiler or a CUDA installation.

The GPU tests need a compatible GPU and driver. They run each GPU solver in the build and compare it with the CPU, including flood expansion and recovery after a simulated failure. Shallow water crosses the grid at eight bearings in two of these tests, once on a gentle slope and once on a steep one. The DirectCompute tests also check buffer reuse across site changes and narrow channels with dry banks. The site tests check parallel terrain generation, cache reuse and invalidation, and progress during startup and shutdown.

Other tests cover the following cases.

- Thin streams on slopes of up to 1:2 in four directions. Their depth and force must match Manning's equation.
- A dam break in four directions, flow along five bearings, momentum transport, and plume width at 13 angles.
- A plume with sharp edges, which must never get muddier than it started.
- A dam break onto a dry, rough bed. Its front must land close to that of a separate, finer solver.
- Sediment conservation, grain sorting, settling rates, saturation and drainage, downhill transport, gravity in still water, protected wedges, and thin or mixed deposits.
- Awkward cases, such as drying shorelines, a diagonal sandbar, repeated cuts and deposits on a sloping 25 cm bed, cuts and fills at the depth limit at the same time, speed changes, blocked writes, and soil that returns to the springs.
- Soil that the mod lends to the water, through a speed change and a stop. Every bit must come back, and nothing may change at speed 200.

The `eddies` test compares gusts, sand roughness, a narrow slot, a drowned drop, a hydraulic jump, a pool below a steep slope, a pillar, and two mirrored bends with published values. It also checks that a straight river stays wide, that eddies never create soil, and that the number of threads doesn't change the result.

There's also a 512 by 512 column site that runs the mod and its threads for 20 simulated minutes as solo, guest, and host. Separate runs cover three minutes at speed 10,000, an obstructed outlet, soil that waits across visits in all three modes, and the last co-op send. The co-op tests compare the players' terrain byte for byte. The `diagnostic` case checks for zero terrain writes and unchanged waiting soil in all three roles.

The `lapse` and `site_lapse` tests need an NVIDIA GPU. The first erodes a small valley at two bed speeds, checks that every cubic meter is on the bed, in the water, or off the map, and compares a run through the game with one that skips it. The second runs the whole mod on the made-up site, on a changed map, on an untouched one, and at 25 cm, and checks that the next solver takes over when the card refuses. It also saves while the river runs, reloads, goes back to older saves, and digs in between. Each time, the soil that waits must equal what the river took from that ground.

The native column test checks that the sand fraction stays constant over 10 deposition and erosion cycles, both with and without deposit history. The `reload` site test switches between two sets of saved columns on the same map as solo, host, and guest. It checks both grid sizes and reuses the player slot, site address, and map cache.

The water tests compare an open waterfall with a blocked crest and feed the solver fresh or frozen depth readings. They run at 25 cm on the CPU and each GPU backend in the build. A frozen survey can sustain an artificial current after a pond should have drained. The mod reads water depth from the game and has no direct indication that the game has stopped updating a block. Its own DirectCompute tile skipping is separate.

If your computer can run both GPU solvers, you can time them against each other:

```powershell
.\build.bat compare
```

This runs the same 512 by 512 channel through CUDA and DirectCompute for seven 2-second intervals and alternates which one goes first. The first interval is a warmup, and the result is the median of the other six. The time includes transfers, tile preparation, flow, stress, and turbulence, but not rendering or terrain writes. It fails if any bit of the two results differs. A match on one GPU doesn't guarantee the same rounding on other drivers. To use recordings of Valley instead of the channel, add one or two absolute paths. The file format is in `tests/compare.cpp`.

Use `.\build.bat compare --full` for a timing comparison with both workers at 100% and no benchmark pauses. The default benchmark retains the original pauses for comparisons with earlier versions. Use `.\build.bat compare --paced` to check that DirectCompute at the default cap matches the original CUDA schedule. You can add the same recording paths after either option.

To check it in the real game, add `self test = 1` to `mod_configs\rak_erosion.ini`. Erosion then starts 10 seconds into each solo site. When the original ground is ready, the mod logs how it compares with the live ground, digs a test patch, checks that the rebuild ignores the dig, and restores the patch. Remove the line when you're done.

## How it works

This part is for anyone who wants to know where the numbers come from. You don't need it to play.

There are four solvers. With `gpu = 1`, `time lapse = 1`, and `25 cm grid = 1` (the defaults), the mod first tries the time lapse on CUDA at 25 cm, then at 1 m. If neither is available, it tries the 25 cm solver on CUDA, then on DirectCompute with the default Windows graphics adapter. Both of those compute flow and sediment transport at 25 cm, one flow cell per terrain column, and a CPU worker handles bed changes. With CUDA, the worker times each burst of one to eight substeps and aims for 4 ms per burst. A single substep can take longer than that. With DirectCompute, it splits each substep into two bursts. Pausing between bursts keeps the same substeps and updates the wet area at the same points. In a live game, a slower solver can receive a different water survey on its next update.

The two 25 cm GPU solvers share their equations in `src/flow.inl`, and they're written to round the same way. Both use explicit fused products and the same cube root for spillways, and both flush subnormal single-precision values to zero. The shader also corrects the rounding of division and square roots. DirectCompute needs double precision only for the sediment that leaves the map.

With `gpu = 0`, or with both `time lapse = 0` and `25 cm grid = 0`, the mod uses the 1 m CPU solver. Set them before you start erosion. The mod also uses that solver if neither GPU solver starts or the original map is over the host memory budget. If the GPU fails during a run, the CPU continues at 25 cm to keep the water and sediment. `modloader.log` says which solver is active. Changing resolution leaves the existing terrain alone, and that includes any patterns from earlier runs.

### Time lapse

The time lapse keeps the water, the soil in it, and the bed on the card, in `src/lapse.cu` and the files that it includes. Each update runs two seconds of water in small steps, or half a second at 25 cm, and then changes the bed once. It uses only published river physics, without the limits that the other solvers need for play:

- Digging, banks, and slides of loose soil use the same thresholds and rates as the other solvers. Original ground wears at the rate of a natural streambed, and gets stronger as water cuts it.
- Loose soil slumps wherever it's too steep, even on rock and gravel. The map's own steep ground stays, however steep it is, until water undercuts it.
- The soil that a current holds follows [Engelund and Hansen (1967)](https://resolver.tudelft.nl/uuid:81101b08-04b5-4082-9121-861949c336c9). More than that settles, and less picks up loose soil.
- Up to speed 250, or about 4 at 25 cm, the bed changes at its real rate for each second of water. Above that, each update counts 2, 5, or 10 times, which is the morphological factor in [Delft3D-FLOW](https://content.oss.deltares.nl/delft3d4/Delft3D-FLOW_User_Manual.pdf). Factors over 10 change the river's course, so the mod doesn't use them.

At speeds up to 250, the physics is the same as in real time, apart from the soil that the springs bring. I ran Valley's river for 26 days in real time and at speed 5,000. On days 2 to 26, the amount cut differs by about 1% at most, and the changes to the ground correlate at 0.99. This run uses the solver alone, and is from before the riverbed started in balance.

The other maps have older runs, from before the original ground got tougher. The rivers in them dig more than in this version, the ground has a single soil, and the soil that leaves the map doesn't come back. The following table shows the soil that each map lost at speed 5,000, compared with real time:

| Map | River days 0 to 2 | After that |
| --- | --- | --- |
| Valley | 5% more | 2% more on days 2 to 4, 6% more on days 4 to 40 |
| Quackistan | 1% less | 3% less on days 2 to 3 |
| Sawtooth | 2% less | 4% less on days 2 to 4 |
| Stonefall | 1% less | 1% less on days 2 to 4 |
| Minetown | 4% less | 18% less on days 2 to 4 |

These are averages over the days. The last stretch of Valley's river fills up and digs itself out again, and the two runs do that at different times. On single days after day 8, the fast run had lost from 30% less to 75% more.

The mod gives the card the game's ground four times a second and writes the changes back, the largest first. The solver already flows over changes that the game hasn't written yet. If more than about one cell in 500 gets over 1.2 m ahead, the river waits.

### Flow

This section and the next ones describe the solvers other than the time lapse. The game supplies a depth survey every 2 game seconds. In deep water, the solver moves the upper 4 m and counts the whole water column in the pressure head. Currents carry momentum around turns on a [staggered grid](https://www.mdpi.com/2311-5521/5/3/149). Manning friction uses both velocity components, so rotating a straight river doesn't change the drag. At a drop, only the water's own depth pushes it over the edge. On a slope, the full fall of the bed drives it, even where [each step between cells is taller than the water is deep](https://arxiv.org/abs/1206.4986). When water breaks onto a dry bed, friction sets the speed of the front. In a test with 1 m of water, the front lands within 2 m of a separate, finer solver after 16 seconds.

### Erosion and settling

Each exposed soil gets its own erosion threshold. The force on the bed follows the square of the current's speed, plus what turbulence adds. The [wetted bank face](https://www.hec.usace.army.mil/software/hec-ras/documentation/HEC-RAS_BSTEM_Technical_Reference%26Users_Manual.pdf#page=31) sets how much area can erode sideways, and all faces draw from the same soil. Each bed update can scour down by at most 5% of the local water depth, which follows the [Delft3D-FLOW DzMax parameter](https://content.oss.deltares.nl/delft3d4/Delft3D-FLOW_User_Manual.pdf#page=397). The water can respond to the new channel before the next cut.

Sand settles at 3 cm/s, and silt and clay settle together at 1 mm/s. The rate depends on how much more the water is carrying than the current can hold. In still water, the fraction still suspended after time `t` is `exp(-settlingSpeed * t / depth)`. The model uses a simplified [settling flux](https://www.hec.usace.army.mil/confluence/rasdocs/d2sd/ras2dsedtr/6.1/model-description/deposition).

Mobile sand is 0.25 mm quartz grains. The [Rouse number](https://www.hec.usace.army.mil/confluence/rasdocs/rassed1d/1d-sediment-transport-technical-reference-manual/bed-change/rouse-diffusion-method) compares their settling speed with turbulent mixing. The Greimann suspended fraction, van Rijn-Wu bed speed, and Soulsby-Whitehouse threshold for loose grains are all in the [HEC-RAS 2D sediment manual](https://www.hec.usace.army.mil/software/hec-ras/documentation/HEC-RAS%202D%20Sediment%20Technical%20Reference%20Manual-v6.4.1.pdf#page=36). The mod uses its bed stress as an estimate of the stress on grains, and it combines travel times near the bed and in suspension.

Only the suspended share of the sand mixes sideways with the water. The [horizontal diffusion coefficient](https://www.hec.usace.army.mil/confluence/rasdocs/d2sd/ras2dsedtr/6.0/model-description/total-load-transport-equation/horizontal-diffusion-coefficients) is half the shared water depth times shear velocity, with an allowance for the mixing that the numerical scheme adds. When a current runs diagonally, part of the load can cross two connected faces in one flow step. Otherwise the grid would spread a plume too far sideways, mostly in straight diagonal streams. That step is the [N scheme](https://ntrs.nasa.gov/api/citations/19950017045/downloads/19950017045.pdf), which spreads least among simple schemes that never create negative loads. Between the eight grid directions it still spreads too much, so a second flux takes back the remainder. A limiter keeps that flux from making any cell muddier than its neighbors. In a test at 13 angles, a plume 2.15 m wide stays within 1 cm of its expected width.

The 1 m solver has one more step, because it has to turn the mean change in each flow cell into a profile on the game's 25 cm columns. It adapts [piecewise parabolic reconstruction](https://mom6.readthedocs.io/en/main/PPM.html) to preserve volume and match adjacent profiles, follows sloping beds, and blends the sand share across cell edges.

If a player's edit exposes rock before a cut arrives, the mod subtracts the canceled load from the water or the estimated export. The log compares the volume cut with everything deposited, suspended, exported, and pending. Pending here means unwritten fills minus unwritten cuts.

### Turbulence, bends, and sand waves

The flow solver knows only the mean current over the depth, so the mod adds what the mean hides. Each piece follows published measurements or the equations of an established model.

- The force on the bed swings around its mean, so erosion starts at about half of the soil's threshold. The curve comes from [van Prooijen and Winterwerp (2010)](https://repository.tudelft.nl/file/File_ef137a2e-2952-4b8d-91aa-a921540c6380).
- At an underwater drop, the current leaves the bed where the drop is steeper than about [10 to 17 degrees](https://esurf.copernicus.org/articles/11/575/2023/esurf-11-575-2023.pdf). The mean force behind it follows [measurements behind a step](https://tmbwg.github.io/turbmodels/Backstep_validation/cf.exp.dat). Equation 3.6 in the [Scour Manual](https://open.rijkswaterstaat.nl/publish/pages/100681/157326_001.pdf) gives the turbulence and how it fades.
- A hydraulic jump turns 7% of the head that it loses into turbulence at the bed. That matches the near-bed measurements of Liu, Rajaratnam, and Zhu (2004), as [replotted in a later paper](https://arxiv.org/abs/2605.05585).
- Eddies stop deepening a pool near the depth that Dietz (1969) gives, as [quoted by van Rijn (equation 2.3)](https://www.leovanrijn-sediment.com/papers/Localscour2013.pdf). Past that depth they still lift soil, but they no longer dig. The test compares the result with [measured pools below fast water](https://files01.core.ac.uk/download/pdf/193232435.pdf) (Hoffmans and Verheij, equation 28).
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
- Each terrain column holds four layers. If sand and dirt already occupy the top two slots of a full column, both can grow in place. Otherwise a full column refuses a load it can't represent. With just one free slot or a very thin deposit, the larger fraction can still take the whole layer.
- In [measurements](https://www.engr.psu.edu/ce/hydro/hill/publications/jhe_06.pdf), the mean force under a hydraulic jump's roller nearly vanishes. In the mod it doesn't.
- The pit in front of a pillar reaches about half the depth that HEC-18 gives at speed 200, and a quarter at speed 20. HEC-18 is an upper bound for bridge design.
- Stopping forces the soil to settle, and the excess that leaves an open river is an estimate.
- Soil from the springs stands in for the hills upstream of the map. The amounts are estimates.
- On the 1 m grid of the time lapse, a narrow new channel can turn in square corners.

## License

RakErosion is under the [MIT license](LICENSE). The headers in `third_party/veil-sdk` are from [Dirt Town Mod Loader](https://github.com/veilednet/DirtTownModLoader) and have their own MIT license in that folder.

The CUDA ZIP includes NVIDIA's statically linked runtime under the [CUDA Toolkit license](https://docs.nvidia.com/cuda/archive/12.9.0/eula/index.html). See `LICENSE-CUDA.txt` in that ZIP.
