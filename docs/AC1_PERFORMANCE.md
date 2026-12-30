# Assassin's Creed (2007): performance

From about 30 fps to the 60 fps cap in the slowest place found so far, on an
M2 Pro at 2560x1440 (2026-12-30). What was slow, what was changed, how it was
checked and how to build and measure it. The port itself is described in
[AC1_WINDOWS.md](AC1_WINDOWS.md).

## Results

AC1 runs each frame on one thread, and the port holds it to 60 fps
(`SCIMITAR_MAX_FPS`; above that, bodies stretch more). So besides the frame rate, the
measure is that thread's processor time per frame: below 16.7 ms there is
room left. It includes about 0.7 ms spent waiting out the cap.

| Scripted scene | Before | After | Game thread, after |
|---|---|---|---|
| Village, where the open world starts | 29-31 fps (over 30 ms) | 60 fps | about 13 ms |
| Sprint over the rooftops | not measured | 60 fps | about 9 ms |

- "Before" is a build with `-O2` everywhere, which is already faster than the
  README's command (see Building).
- In the village, everything up to the profile-guided build brought the thread
  to 16.2-16.7 ms; the single NaN check, the vector type and the cheaper draws
  then to 12.2-12.5 ms (three alternating rounds).
- Played by hand for 7 minutes, including the village: 60 fps apart from start-up, a
  few single slow frames, and pauses of 0.5 to 1 s when switching to another
  app. Those are probably `nextDrawable` waiting for a hidden window (it
  gives up after a second); this has not been confirmed.

At 5120x2880 (since render targets no longer take guest memory; before, the game
stopped with "guest heap exhausted"):

| Scripted scene | Frame rate | Game thread |
|---|---|---|
| Village | 59.7 fps | about 15 ms |
| Sprint over the rooftops | 60 fps | about 10 ms |

Played by hand at 5120x2880 for a few minutes too: 60 fps apart from single slow
frames and the pauses of up to a second described above.

**Not measured:** Damascus, Acre and Jerusalem, long sessions, other Macs.

## What was slow

Not the graphics card. A PC of the time ran this code natively; here the
translation added work that the original never did.

| | Was | Is now | Where |
|---|---|---|---|
| SSE | many packed operations done lane by lane | NEON | `runtime/include/scimitar/sse.h` |
| Loops | cut in pieces by chance hits of function discovery | whole, in one function | `recomp/src/flow.cpp` |
| Registers | all written to the `Context` and read back around every call | only those the callee or caller needs | `RegAbi`, `recomp/src/emit.cpp` |
| x87 | a stack in memory with tags, for every instruction | locals between jumps and calls | `emit.cpp`, `x87.h` |
| NaN checks | after every SSE operation | once per stretch of straight-line code | `NanRun`, `emit.cpp` |
| Indirect calls | two cache lines and a `call_once` per lookup | one cache line | `runtime/src/runtime.cpp` |
| Submission | all GPU work at Present, while the game waited for its queries | also every 300 draws | `platform/win32/d3d9_metal.mm` |
| Constants | ranges worked out at every draw | once per program | `d3d9_metal.mm` |
| Shaders | compiled at their first draw, 20-110 ms each | in the background from creation | `ShadersAhead`, `d3d9_metal.mm` |

The early commits come from this repository's AC2 port. Link-time
optimisation with a recorded profile is what the GTA IV recompilation uses.

### Registers across calls

`RegAbi` looks at the whole program: what each function reads, what it changes,
and which callee-saved registers it gives back, found by following its pushes and
pops. It starts from optimistic promises and withdraws those that do not hold until
the rest agree. Calls through pointers and imports follow the calling convention.
PE games only.

### One NaN check per stretch

arm64 and x86 give the same results except for the bits of some NaNs. A NaN
operand gives a NaN result, so when the last value of a chain is a number, all
before it were. The stretch therefore runs unchecked, its last values are
checked, and it is redone exactly from its starting registers if one is a NaN.
Dropping the check would change results: AC1 meets a NaN in about one stretch
in 5,000. PE games only.

### Shaders ahead

The game creates about 3,400 shaders in its first seconds, and draws with few of
them at first. A draw never waits for the background threads' queue, is never
skipped, and uses the same MSL text as before. A vertex shader's MSL also depends
on the vertex declaration, which is guessed; a wrong guess costs one useless
compile. The very first start compiles for about 50 s in the background; later
starts find everything in Metal's cache in about 1.5 s.

What remains is making the *pipelines*, still done at the first draw: about 1 s once,
when a completely new place appears (2.8 s before this change).

## Checks

The aim was the same results, bit for bit, not nearly the same.

- **SSE:** old and new translation compared on random input, 130,000 runs:
  no difference. A planted error was found.
- **x87:** the same for 1,622 functions, 20,591 runs: no difference.
- **SSE in the running game** (`SCIMITAR_RECOMP_CHECK=3`): more than 536
  million stretches in each of two scenes computed both ways: no difference. A planted
  error was reported.
- **Registers in the running game** (`SCIMITAR_RECOMP_CHECK=1` and `2`): no
  violation.
- `ctest`: all tests pass.
- By hand: picture and movement look normal.

The random-input comparisons were made with throwaway tools that are not in this
repository; the in-game checks are. The Mac games, Revelations and Prince of
Persia share this code and have **not** been built or run with it.

## Building

The README's command sets no optimisation level for the runtime, the Windows layer
and the renderer. For speed:

```bash
OPT="-O2 -flto=thin -fprofile-instr-use=$PWD/ac1.profdata -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled"
cmake -S . -B build-fast -DSCIMITAR_FULL_IMAGE=ON -DSCIMITAR_GAMES=ac1 \
  -DAC1_EXE=/path/to/AssassinsCreed_Dx9.exe \
  "-DCMAKE_CXX_FLAGS=$OPT" "-DCMAKE_OBJCXX_FLAGS=$OPT" \
  "-DCMAKE_EXE_LINKER_FLAGS=-flto=thin" "-DSCIMITAR_AC1_GEN_OPT=$OPT -gline-tables-only"
cmake --build build-fast -j 7 --target ac1
```

Without a profile, leave out the three options about it. To record one, build in
another folder with `-O2 -fprofile-instr-generate` for the three compile options
and `-fprofile-instr-generate` for the linker, play the slow places with
`LLVM_PROFILE_FILE="$PWD/run%c.profraw"` set, and merge:

```bash
xcrun llvm-profdata merge -o ac1.profdata run*.profraw
```

`%c` keeps the profile on disk while the game runs, which is needed because it
quits without running exit handlers. A profile belongs to one version of the
translator; record it again after changing the generated code. It is made from the
game's code, so it does not go into this repository.

## Measuring

| Variable | What it does |
|---|---|
| `SCIMITAR_FPS_LOG=path` | "seconds frame" every 300 frames |
| `SCIMITAR_HITCH_MS=N` | reports each frame longer than N ms |
| `SCIMITAR_D3D_QUERY_TRACE=1` | every 100 frames, where the frame's time goes |
| `SCIMITAR_COMMIT_DRAWS=N` | draws between commits (300; 0 = only at Present) |
| `SCIMITAR_SHADERS_AHEAD=N` | background shader threads (3; 0 = off) |
| `SCIMITAR_RECOMP_CHECK=1`, `2`, `3` | set while *translating*: builds in the checks above (slow) |

F6 shows the statistics in the game. To log a session of the app:

```bash
open --env SCIMITAR_FPS_LOG=/tmp/fps.txt --env SCIMITAR_HITCH_MS=25 --stderr /tmp/ac1.log AC1.app
```

Compare builds in alternating runs of the same script: at the cap the frame rate no
longer shows a difference, the thread's time does. Metal keeps compiled shaders
per bundle identifier, so a first run after a change of shaders is not comparable.
