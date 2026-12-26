# hamachi-next: the next C engine

Hamachi-emu ships two C engines from now on:

| | Stable | Next |
|---|---|---|
| Branch | `hamachi` (tag `engine-stable-0.1.5.3` = da16a9f) | `hamachi-next` (from da16a9f) |
| Promise | runs what 0.1.5.3 runs; fixes only | faster, improved release by release; may break things |
| Changes | bug fixes the user asks for, merged into next too | speed work, structural changes |

The Rust CPU engine (v0.2.0 work) is frozen: no speed gain in sight, and the language makes
little difference to that. The C engine stays.

## Why this split (2026-12-17)

The user felt 0.1.5.3-beta2 was slower than 0.1.4. On the Fold7, with the released engines
unchanged (each in a debuggable app build, same Mac, overlay disk):

| run | to login window | 200 spawns (s) | shasum 50 MB (s) | sort 300k (s) |
|---|---|---|---|---|
| 0.1.4 #1 | 31.2 s | 8.7 / 10.5 / 10.4 | 1.3 / 0.9 / 5.6 | 2.2 / 2.4 / 2.2 |
| beta2 #1 | 39.4 s | 9.1 / 10.4 / 10.0 | 2.4 / 1.3 / 2.1 | 2.1 / 1.7 / 2.1 |
| 0.1.4 #2 | 45.2 s | 10.1 / 8.4 / 8.9 | 3.7 / 1.1 / 1.3 | 2.8 / 2.1 / 1.6 |
| 0.1.4, cool | 28.9 s | (phone locked: not valid) | | |

No gap beyond run-to-run noise. Login times grew run after run with the phone's heat: after
~30 minutes of use it reached Thermal Status 4 (skin 47 °C), and while charging over USB it does
not cool below ~38 °C. After login, with nothing open, the Mac kept ~3.8 host cores busy.

So "it feels slower" is more likely heat than code, and the current engine is as fast as 0.1.4:
tuning the current design further stops here; the next engine aims higher.

What differs between the two releases (for the record):
- Engine: d7f4122 (keep segments, code mask, far chains) and 4601e85 (ISB skip, switch flushes
  learned from kernel PCs). d8c5a23 / 13e5397 (ARMv8.2 emulation, ID registers) do nothing on a
  CPU that has every feature. 0.1.4's engine already held most commits dated after it.
- Defaults the app's library sets (5506528, not in 0.1.4): `HV_SYNC_WAIT=1`, `HV_KEEP` 15 -> 28
  on 10 GB phones, balloon automatic, ADPF hints only lasting GPU threads (shader threads no
  longer hinted).

## Quick and full

**Quick** (`android/quick.sh`, about a minute, no Mac started): the engine's own tests, then short pieces of a real
macOS run ("scenes", tests/scene.c) with this tree's engine and an older one in turn. It says whether both went through
the same registers at every exception and left the same memory, and how many cycles each took. For every change to
translated code, the TLB, exceptions or system registers, before anything else:

    android/quick.sh                  this tree against the last commit
    android/quick.sh 7410357          against another one
    android/quick.sh where web        the first exception at which the two part
    android/quick.sh cut name         a new scene, of the Mac suspended in the app right now

A scene is the CPUs' registers, the interrupt controller and the guest pages that get touched from there on (at most
20000, 312 MB). One thread runs the CPUs in turn (until WFI or WFE, or 300 exceptions); the counter moves only when it
is read and jumps to the next timer when all sleep. So it does the same every time, and nobody waits.

**Full** (a whole Mac on the phone, as below): what scenes cannot show. CPUs at the same time (locks, shootdowns), GPU,
video decoder, disk and network, memory pressure, heat, and what it feels like. Before a build goes out, for changes in
those parts, and to confirm a gain the quick test found.

How far to trust it (Fold7, 2026-12-23; scenes: apps opening, YouTube loading, a film playing, the calm desktop):
- The same engine twice: cycles within 1 %, instructions within 0.1 %. (A whole Mac: 2-3 %, 2.5 minutes a condition.)
  Since then corrected for the clock (quick.py, fit) and printed with its standard error: 0.3-0.7 % on the mean of four scenes; ROUNDS=4 for less.
- They reach 75 % of the lines of translate.c, 82 % of mmu.c, 76 % of memop.c (clang's coverage: build scene with
  `B=build/cov CC="<clang> -fprofile-instr-generate -fcoverage-mapping"`). Not reached: IC IVAU from a JIT, kept
  translations, most of the rarer system registers.
- Six engines broken on purpose where scenes go (TLBI by page and by range, SPSR, DC ZVA, sign extension, writes to
  code pages): all six noticed. Three broken where they do not go were not: the engine's own tests are for those.
- "First run" overstates translation: on a whole Mac that is about 3 % of the cycles while apps open (see "Making a
  translation cheaper"). Judge by "again" unless the change is about starting something for the very first time.
- A scene has about 350,000 blocks, a Mac after a login up to 8.4 million. What pays only with many of them (large
  tables) looks worse here.

Checked against a whole Mac once (b7d7656, a page's blocks together in the block table; old, new, new, old from one
kept desktop, 37.9 °C at the start): quick said 9.7 % fewer cycles in first runs, 1 % after. The four apps' windows, summed:
first opening 21.9 -> 19.5 s (Calculator 5.6 -> 4.6; System Settings 8.1, 8.5 -> 8.3, 6.4), second 18.5 -> 18.4 s.

Scenes hold pages of macOS and of the test Mac's memory: they stay on the phone, never in git. They belong to one
version of the saved structs: when those change, cut them anew.

## Measuring (do this for every change)

- Boot the Fold7's Mac with `HV_DISK_OVERLAY=1`; time to `requested by: loginwindow` in
  `hayate-serial.log`; log in; after 2 minutes run in Terminal:
  `b(){ TIMEFMT='%E'; time (for i in {1..200}; do /usr/bin/true;done); time (head -c 50000000 /dev/zero|shasum >/dev/null); time (seq 1 300000|sort -n|md5 >/dev/null) }; b; b; b`
  (type it in pieces of ~30 characters: longer KEY text drops characters).
- Start each run with the phone cool (Thermal Status 0, skin <= 38.5 °C) and the screen on and
  unlocked (the user unlocks; never by us). Alternate builds, 3+ runs each, compare medians.
- Also: idle host CPU at the desktop (ticks of the app's process over 60 s), and
  `simpleperf stat` cycles to the login window (less noisy than seconds).
- `adb exec-out` does not return the remote exit status: grep on the PC side.

## Plan

### 0. Heat and idle CPU first (bottleneck first): measured 2026-12-18

Fold7, 0.1.5.3-beta2-dev-alpha, macOS 27.2, 4 CPUs, 4 GB, overlay disk, nothing touched after login.

**The engine does not burn CPU while the guest idles; the guest is not idle.**
- 99.6% of the app's user cycles are the 4 vCPU threads (2, 5 and 10 minutes after login); ADPF,
  display and GPU threads together are under 1%.
- 78-86% of the cycles are translated guest code, 14-21% the engine's library (largest:
  `hv_ijc_resolve` 1.4-3.8%, `hv_ijc_fill` 1.0-1.9%, `hv_mmu_walk` 0.7-1.3%).
- At the same moment the guest's `top` said 0.56% idle and the host spent 3.95 cores: they agree.
- The load is macOS's work after a login: load average 528 at 3 minutes, 133 at 5, 26 at 7. Many
  daemons, none running away: Siri / Apple Intelligence (Siri AI, modelcatalogd, siriactionsd), Spotlight
  (corespotlightd), BiomeAgent, shortcuts, softwareupdated, ValidUpdater, widgets.
- At 10 minutes the CPUs were still busy most of the time. Not known: whether it ends sooner on a disk
  that keeps its changes (the overlay throws finished work away, so every test boot does it again).

**Power, not skin temperature, sets the speed, and within seconds.** `scaling_max_freq` (cpu0 / cpu7),
booted from cool (hardware maximum 3.53 / 4.47 GHz):

| time since start | limit, GHz | skin |
|---|---|---|
| 0-14 s | 3.53 / 4.47 | 37.9 |
| 20 s | 2.23 / 2.25 | 37.9 |
| 24-41 s | 2.00 / 1.96 | 37.9 |
| 48 s (login window, little load) | 3.53 / 4.47 | 37.9 |
| 65-200 s (after login) | 1.79 / 1.69 | 40 |
| an earlier run, hot from the one before it | 1.36 / 1.40 | 42 |

The limit was gone within a minute of stopping the Mac. So sustained speed is the number of host cycles
(really: energy) per guest instruction; more clock is not to be had.

**The 5506528 defaults.**
- ADPF: switched live three times each way at ~1.4 GHz: 9.0 G instructions/s off, 9.4 on, spread
  8.4-10.4. No difference seen under the limit. Not tested while cool.
- `HV_SYNC_WAIT`, `HV_KEEP`, `HV_BALLOON`: not A/B'd. The counters bound them: waits for TLBI acks
  1-6% of one CPU; all translation 0-8% of the time, with the kernel's code (what KEEP protects) a small
  part of it; the balloon asked for 128 MB once in each run.

**Measuring, changed by this:** seconds depend on the limit of the moment. Compare host instructions and
cycles for the same guest work (`simpleperf stat`), and log `scaling_max_freq` beside every run.

**Next from here:**
1. vCPU count (2, 3, 4, 6) under the power limit: same guest work, cycles and time.
2. Phase 1 and 2 as below: they cut cycles per guest instruction, which is what is left.
3. Audit of `HV_SWITCH_FLUSH=3`: its sampled check found an entry with no mapping left once in two
   runs here, and three times in a Pad 6 log (never an entry for another page). Probably a page being
   unmapped at that moment, whose TLBI is still to come; to be shown, since only a sample is checked.
   Until 2026-12-23 the rule hardly ever applied: it looked at `cpu->pc`, not at the TLBI's own address (27-233 whole
   drops a second while YouTube's page opens). With that fixed, two runs each: 0-4 a second with 3 (once 24, once 37),
   0 with 4; pictures a second the same. 3 stays.

### 1. Finer speedups in translated code

From the profiles in hayate docs/HYBRID.md (1-vCPU boot, host instructions in translated code):
TLB checks ~30%, the indirect entry's literal load ~8%, `Cpu` loads and stores ~11%, the
exit-request check at trace entries ~4%. Each is a candidate; measure before and after.

### 2. Structural changes

- Memory: replace the software TLB check with the host MMU where possible (per-address-space
  host mappings), the largest single cost.
- Bigger translation units with register allocation across blocks (fewer `Cpu` spills).
- ARMv8.2 phones: translate SHA512 and the other emulated instructions inline instead of a helper
  call (the restore hashes 373 MB with SHA-512).

### 3. In the app

Both engines in one APK (`libhayate.so` stable, the next one under another name), chosen per
Mac in its settings and applied when the Mac starts. Both export the same JNI names, so a
process loads only one of them.

## Open housekeeping

- The release build uses uncommitted changes to `android/third_party/libadrenotools/lib/linkernsbypass`
  (24 lines in henge-rel; copied into this worktree). They belong in a committed fork, both to
  rebuild releases and because the GPL source we publish should hold them.
- The Rust work (hayate crates, henge's rcpu bridge) is still uncommitted in the v0.2.0 trees;
  it is to be put on an archive branch.

## Hiramasa (0.2.0): work log

Codename Hiramasa, decided 2026-12-20: 0.2.0-beta next, then 0.2.0. Development builds call themselves "0.2.0 dev-beta (Hiramasa)".

**The measure: opening apps** (2026-12-20). A script in the Mac opens Calculator, TextEdit, System Settings and Activity Monitor, three rounds, and takes the seconds
until the window is there. Every run starts from the same saved desktop (`HV_DISK_OVERLAY=1 HV_STATE_ANY_BUILD=1 HV_STATE_FROM=<file>`: the state is kept, the clock does not move on), about
100 s a run with the CPU counters of the whole run; equal settings differ by 2-3 %. Before this (switches changed live in one boot) the noise was 6-10 %, and several first results of that
day did not hold: HV_COLD_SMALL's -16 % is 4 %, the hot tier's "login in 16 s" meant nothing. Let the phone come to rest first: heat and the clock it allows move the measure more than any switch.

| switch | sum of 3 rounds | |
|---|---|---|
| defaults of v0.1.5.3 | 51.6 s (6 runs) | |
| HV_COLD_SMALL (cold parts in side tables) | 49.6 s (6 runs) | on by default since |
| HV_FAR_ADRP, HV_HOIST_CHECK, HV_IJC_HOT2 | 50.1-52.3 s | no gain shown |
| HV_WFI_SPIN=200 | 48.6 s against 47.8 s (3 runs each, with COLD_SMALL) | no gain, 5 % more cycles |
| HV_HOT_TIER (hiramasa-hot2: PC samples, chain order, no copies) | 54.6-60.7 s | slower in every form; shelved |
| HV_AFFINITY=1 / 2 (guest CPUs off the two fastest cores; older measure) | 17.8 -> 19.9 / 19.5 s | slower: higher clock, less done a cycle |

**What the hot tier found**: an interrupt let through by `MSR DAIFClr` could be skipped when the exit behind it was chained; the kernel's idle loop then spun (30 % more instructions). Fixed
here too (OOL_IRQ).

**Where the CPU goes while apps open** (samples, 2026-12-20): translated code 74 %, the engine 24 %, of it 11 % for indirect branches that missed (tags are per process: 90 % of the refills are
code of the shared region). Inside macOS, of 142 CPU seconds: WindowServer 20.5, ColorSync 20.4 (next paragraph), iconservicesagent 6, tccd 5, BiomeAgent 5.

**One branch cache for the shared region in every process** (HV_SR_IJC, branch hiramasa-sr, off): every process whose 32 MB chunks of shared code have the same level 2
descriptors uses one tag for them. It works (107 of 128 chunks, no wrong target in 100 s of checking every hit that passes C) and halves the refills (200K to 100K a second), but the time stays in the noise: 47.6 and 50.8 s with it (the second after its last change), 49.5 s without (one run). What
the refills save (4.7 -> 3.1 % of CPU) the thunk of direct branches to other pages costs again (3.1 -> 4.9 %). Those branches, never chained and looked up 10 million times a second, are the next thing to
look at: inside shared code they could be chained for good. Third idea for this cache without a gain. tests/test_sr_ijc.c does not fit the last rules (2 failures, then it hangs).

**Chained branches that took the long way for good** (found and fixed 2026-12-21, HV_XREFILL, on). A branch chained to another page checks that page's fetch tag in the TLB. Process switches take the
user tags away; the thunk then found the target in the branch cache and nobody put the tag back. Counted by reason while apps open: 4.5-18 million such lookups a second with an empty entry, 1 million to
shared blocks (never chained), 0.5 million where another page had the slot, none where the page had really moved. Now an empty entry goes through hv_ijc_resolve once: 45.3 s against 47.0 s, 490 against 516 Gcyc
(3 runs each, every one with it better than every one without). When the branch cache still has the target the block hash is skipped (44.7 against 45.7 s, within the noise).
HV_SR_IJC tried again on top of it (branch hiramasa-sr2, every checked hit right): 46.1 against 45.6 s, 2 % fewer cycles. Not worth its 1,500 lines; shelved for good.
While apps open the guest's CPUs are idle 30-90 % of the time: fewer cycles shorten the wait less and less. Next to find out: what the opening app waits for (one thread's chain of work, not all CPUs' sum).

**All of it together** (2026-12-21, one build, interleaved, 3 runs each): today's defaults 44.1 s (42.7-46.0) and 486 Gcyc, with HV_COLD_SMALL=0 HV_XREFILL=0 (v0.1.5.3's settings) 50.8 s (49.4-51.8) and 528 Gcyc:
13 % less time, 8 % fewer cycles.

**What an opening app waits for** (2026-12-21; branch hiramasa-wait, HV_WTRACE: every thread switch, who wakes whom, idle CPUs, and the guest's call chains every millisecond; runs as fast with it as without).
One thread. The app's main thread is running 65-78 % of the time until the window is there; waiting for others is 15-20 % (most of it 160-190 short questions to WindowServer), waiting for a CPU 2-5 %.
- What runs beside it hardly matters: ColorSync used a whole CPU more in the second round than in the third, and the same apps opened 3 % faster without it. Holding back background work is not worth building.
- In a warm launch its time is spread over SwiftUI, the Objective-C and Swift runtimes and CoreFoundation; no function over 5 %, 12 % in macOS's kernel. Nothing to fix in one place.
- **The first launch is slow because nothing is translated yet.** Throwing only the translations away before a launch, the Mac itself warm (3 launches each way, alternating): Calculator 4.27 s against 2.83,
  TextEdit 3.11 against 2.20, System Settings 6.14 against 3.38; 13.5 against 8.4 s together, 38 % less with the translations there. (The switch empties TLBs and branch caches too; those are full again in milliseconds.)
  After every start and every resume everything is in that state. In a first launch of Calculator 34 % of the main thread's 11.5 Gcyc are the engine (translating 12 %, lookups and TLB 12 %, loop 4 %), and the translated code
  itself takes 7.6 Gcyc instead of 4.6. Blocks are 5 guest instructions long, 90-140 thousand made a second, about 3 us of CPU each.
- `sample` in the guest is no use here: it stops the app for every library that loads.

**Open: one launch that waited 22 s** (2026-12-20, the last run of the day, defaults). Activity Monitor, second round, 21.9 s instead of 3-4; the only one in 54 runs (648 launches). The guest was mostly
idle meanwhile (3.5 of 4 CPUs in WFI, 930 interrupts a second), no error in the log: something waited for an answer, in macOS (`open` right after `pkill`) or because the engine lost a wakeup. Not looked into.

**The display's identity** (fixed 2026-12-20, devices/pvg_lite.c). macOS's display driver makes up a random UUID at each start unless the display's page holds one as text at +0xa74. ColorSync keeps
a record of every display it ever saw in /Library/Caches/ColorSync/com.apple.colorsync.devices and reads the whole list for each request, so every boot made the Mac a little slower: with 130 records 120 ms a
request, 2.1 s of CPU in 40 s at idle (0.03 s with the list removed), and 20 % more instructions, 9 % more cycles while apps open. The seconds until the apps are open did not change. Records already there stay:
`sudo rm /Library/Caches/ColorSync/com.apple.colorsync.devices` in the Mac clears them (tried on a throw-away disk). 15.6's driver has no such field; which version brought it is not known.
+0x60 = 1 in that page leaves the UUID out, and 27.2 then shows nothing.

## Code made ahead on a miss (HV_AHEAD, 2026-12-21)

A first launch is about 38 % translation (see above). HV_AHEAD=n: a miss also translates up to n statically known successors
in the same page (fall-through, B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ; breadth first), chained to each other while still private,
one cache clean and one publish for all; a raced write or a flush throws the whole batch away. Always on now: one clean instead
of two for a block's hot and cold parts and for a chained site with its conditional branch.

Fold7, cold launches (all translations thrown away before each; Calculator + TextEdit + System Settings, 3 rounds interleaved):
0: 12.89 s, 2: 11.65, **4: 11.48 (-11 %)**, 8: 12.04, 16: 12.29. The usual job: 0: 43.2 s, 4: 43.0, 2: 44.9, 8: +2.5 % with
5 % more cycles and 16 % more L1I misses. Only ~8 % of the blocks made ahead are reached (a lower bound). Default 4.
While YouTube's page opens (2026-12-23, `fah.sh`, resumed desktop, first minute): with 4 / 1 / 0 the engine holds 6.0 / 5.2 / 4.75 million blocks at its end, so most of what is made ahead is wanted
sooner or later and "reached" counts too few; the sums of the pictures shown differ less than two equal runs do (446, 444 with 4; 454 with 1; 422 with 0). No reason to change the 4 for speed.
Memory is another matter: 1 instead of 4 is about 0.8 million blocks and 200 MB less after a minute. So android/host/balloon_auto.c goes down to 1 while the phone has less than HV_BALLOON_LOW + 600 MB
available, and back over HV_BALLOON_HIGH; an HV_AHEAD given by hand stays.
Since 2026-12-23 it follows only a block's sole exit and its fall-through (HvAheadSite.likely), not a taken B.cond: scenes -2.8 % / -3.4 % against following all.
Next: a list of what was translated, kept per Mac and macOS build and translated again early after a start (boot to the
wallpaper and the settling of background work), keyed by page contents so an installer or another build just misses.

## Making a translation cheaper (2026-12-23)

Four scenes, Mcycles, against f4bb330: first runs 4543 -> 3895 (-14.3 %), again 1757 -> 1714 (-2.5 %), same results. In steps:

| | first runs | again |
|---|---|---|
| each instruction decoded once (tables by the top 11 bits, plan_groups' findings kept) | **+8 %**, with 7 % fewer instructions | -0.7 % |
| and the translator's arrays laid out so that they do not clash | -7 % | 0 |
| and no DSB, ISB after patching a branch (CTR_EL0.IDC and DIC), hv_host_missing inline | -8 to -9 % | -0.6 % |
| and a profile for the compiler (android/engine.profdata) | -13 % | -1 % |
| and looking ahead only along sure and fall-through exits | -14 to -15 % | -2.5 to -3.4 % |

- **Count data cache refills, not only instructions** (`simpleperf stat -e raw-l1d-cache-refill:u`). Emit held eleven arrays of
  16 KB and more end to end, so all began at the same place in the 16 KB that a 96 KB, 6-way cache repeats after. The first
  lines of each are used for every block. It was at the edge before (15 M refills in the app scene); one more array and it
  fell over (36-44 M). With a gap before each: 12.4 M. Any new large array in there needs one too (GAP).
- **A small function on a page of its own is dear**: hv_host_missing, 15 instructions, called once a block, took 6 % of a
  first run. Oryon keeps instruction translations only in the small instruction TLB, and between two blocks the guest's code
  goes through it. That is also why the profile helps: the paths taken lie together.
- What a block costs now: about 1,700 cycles more on a first run than later ones, all in all (2,000 before).
- The profile belongs to the scenes and to clang's version (NDK r28c). `android/quick.sh profile` after larger changes; a
  function changed since is simply built without. It is sparse: what scenes never reach is built as usual, not as cold.
- Plain ThinLTO: +0.4 % / +1.3 %; with the profile -0.7 % more on first runs. Not worth it.
- Do not run scenes while a Mac runs in the app: 600 MB each, and Android killed the Mac.

**On a whole Mac it is worth 2-3 %, and nothing one can feel** (`lcyc.sh`: four apps opened from one kept desktop, nothing
translated beforehand, 37.9 C, two runs each in the order 1 2 3 3 2 1; the same build twice differs by up to 4 %):

| | first opening | Gcyc | second | Gcyc |
|---|---|---|---|---|
| before (f4bb330) | 16.4 s | 203.0 | 12.0 s | 161.5 |
| all of the above | 16.1 s | 199.8 | 11.6 s | 157.0 |
| the same, looking ahead along every exit | 16.3 s | 196.7 | 11.6 s | 157.5 |

So the look-ahead rule neither helps nor harms there. It stays for the fewer blocks. An earlier four runs, seconds only: 16.1 -> 16.0
and 12.2 -> 11.9 s. A minute of YouTube right after a resume: 50-57 /s, once 42, as before.

**Why: translating is about 3 % of what the four CPUs do while apps open** (`lprof.sh`, samples of a first round): translated
code 74.6 %, the engine 23.3 %. Of the engine's part about a third is indirect branches that miss their cache (hv_xjump_thunk,
hv_ijc_fill, ijc_resolve, ijc_note_page, ijc_clear_page: 8 % of everything), a fifth the TLB (walks, shootdowns, process
switches: 5 %), an eighth translation. And half of all cycles wait for instructions (raw-stall-frontend 50 %).
**A scene's "first run" is mostly translation: weigh its gain by 3 % here, the "again" column says more about a real Mac.**

## Indirect branches that miss their cache (2026-12-23)

8 % of everything on a whole Mac while apps open: hv_ijc_resolve 4.7 %, hv_xjump_thunk 1.4 %, the rest around them. At the
busiest 282 K such misses a second, 250 K of them into the shared region, and 16.8 K process switches a second. What a miss
puts its entry over: another live process's 63 %, a dead one's 31 %, its own 5 %, nothing 2 %. So it is the many processes that
share the cache, not its size for one of them.

**The lookup is not what a miss costs. The wait for the target's code is.** Four scenes and pairs of them, "again" column:

| | cycles |
|---|---|
| a lookup a third cheaper (branch-free fill; block, generation and page note in one 32-byte entry a target; all of it prefetched at once) | -0.2 to +0.5 % |
| that, and 3 lines of the target's code prefetched | -1.3 % |
| that, and 6, 8, 10, 16 lines | -1.8, -1.6, -2.2, -1.5 % |
| the old lookup and 8 lines, also where an exception returns and where the dispatcher looks up (**kept**, hv_code_soon) | -1.6 % |
| the cheaper lookup and the same | -1.7 %; with a neighbour core reading 32 MB at random 0.6 +- 0.9 % better than the line above |

The cheaper lookup was 2 MB a CPU and a second way through the ijc_seq protocol for nothing that can be measured, so it is out.
Kept, with a new profile, all four scenes: first runs -0.1 %, again **-2.6 %**.

Also without gain: a block that prefetches the block its exit leads to (a word at each block's start, filled in as the exit is
chained: +2.8 to +3.7 %, of it +2.3 % for the word itself, a NOP); prefetching what a TLB fill reads (page table's result, code_pages,
whint, the data) and the entries a process switch brings back (-0.4 % against the kept -1.6 %: worse, if anything).

Where the scenes' cycles wait: for instructions 42-44 %, for data 19-23 %; 33-65 M L1I refills, 5-10 M instruction TLB refills and nearly as
many walks in 6.6-8.9 Gcyc; mispredictions 1.1 % of branches.

**On a whole Mac it cannot be told from nothing** (`lcyc.sh`, 575155a against this, four runs each in the order o n n o n o o n, one
kept desktop, 38 C at the start; mean and standard error):

| | first opening | Gcyc | second | Gcyc |
|---|---|---|---|---|
| before | 17.4 +- 0.4 s | 191.0 +- 3.2 | 15.1 +- 0.5 s | 151.6 +- 2.0 |
| after | 18.4 +- 0.5 s | 188.0 +- 0.8 | 15.5 +- 0.6 s | 147.9 +- 0.4 |

Cycles 1.5 and 2.4 % fewer, but the very first run had 2.5 GHz and the others 1.9-2.1, and cycles go with the clock (a wait for
memory is more of them): corrected for that 0 +- 1 % and 2.5 +- 1.5 %. The seconds are, if anything, longer (System Settings 5.4 -> 6.5 s in the
first round, the other three alike). To see whether the change could be slower after all, **four copies of a scene at once on cores 4-7**, so with the
clock a full phone gives, wall time, a b b a in turn: YouTube loading 1.3 +- 0.4 % faster (as many cycles fewer), apps opening 1-2 % (one
group of three 15 %, a disturbance). So about 1 % is what it is worth, and it stays.

**Changes of 1-3 % are below what a whole Mac shows in eight runs.** Four copies of a scene at once take a minute and show 0.5 %.

## Blocks that go on past conditional branches (HV_SUPERBLOCKS=8, HV_JOIN=7, 2026-12-23)

A block was 4.9 guest instructions long on average as it ran, 70 % of them ended in a conditional branch, and every one checked the TLB
anew for the same few base registers. Now:

- A block goes on past up to 8 conditional branches (goes_past): the taken side leaves out of line, as ever. Not past one that goes back,
  which is a loop's. **The groups of accesses that share a TLB check go on with it** (plan_groups decides, translation follows `goes`).
  A store after a branch does not join reads before it: they would ask for a writable page on its behalf.
- It ends where another path of the page comes in (page_labels: the targets of the page's B, B.cond, CBZ, TBZ, looked for in the 128
  instructions around the block's and those before and after them, 16 at a time). Without that the same code is made once for each way into it.
- A block made ahead for the one just before it takes the place of that one's last jump, when nothing lies between.

What each does, cycles in the scenes app and web against 2a34c0b (first, again; +- 0.3):

| | first | again |
|---|---|---|
| past 1, 3, 8 branches, groups with it | +1 to +2 % | -0.2 to +0.3 %, though 4 % fewer instructions |
| and an end at labels, next block in place of the jump (3 branches) | +3.7 % | -3.0 % |
| 8 branches instead of 3 | the same | the same to -1 % |
| that, with the compiler's profile renewed | app +0.8, web +2.0, film +2.0, desk +0.4 % | app -3.4, web -2.6, film -2.9, desk -3.8 % |
| that, the labels looked for without branches (**kept**) | app +0.2, web +1.0, film +1.7, desk -1.2 % | **app -3.3, web -2.5, film -3.0, desk -3.6 %** |
| no end at labels, only no going past them (HV_JOIN=5), against the kept | +3.9 % | +2.0 % |
| HV_JOIN=15 (what surely follows does not count as ahead) with HV_AHEAD=2, against the kept | +0.6 % | -0.4 % |
| HV_FALLTHRU=1 on top | -0.1 % | +0.2 % |

22 % fewer blocks, 23.4 instead of 21.7 words of code to a chain slot. The old HV_SUPERBLOCKS (no shared checks, no labels) was 3 %
slower. The model in tests/regions.c had promised 7 % fewer words and got 3.5 %: labels end most of what it joined.

In translated code: 12 % fewer branches, 5 % fewer L1I refills, 8 % less waiting for instructions, no more mispredictions. The translator
mispredicted 36 % more: a third of that went when the search for labels lost its branches; the rest is loops over a block's exits, now 1 to 9.

HV_AHEAD=0 gives another 2 % again and costs 7 % first: what is made ahead and never runs lies between what does. Not taken.

**Correct?** The 13 tests; the scenes end with the same registers and memory; and random programs (test_memfast: branches ahead, accesses at
the ends of a page, a read-only page, a missing one, a handler that hashes every fault) give the same with joined blocks as with
plain ones: 3,400 programs, half of them with faults. Two errors planted on purpose were found by it. (Its first version could not
have: its pages lay in a line in RAM, so another page's addend was right too, and its favourite bases were x6 and x28, which never share a check.)

**A whole Mac** (lcyc.sh, old new new old from one kept desktop, 38-40 C at the start):

| | first opening, s | Gcyc | G instructions | second, s | Gcyc | G instructions |
|---|---|---|---|---|---|---|
| before | 18.0, 18.8 | 191.1, 190.3 | 291.7, 290.8 | 14.8, 16.6 | 148.3, 163.3 | 282.9, 311.1 |
| after | 17.7, 17.2 | 179.4, 185.6 | 280.0, 284.3 | 13.8, 16.4 | 144.0, 146.4 | 276.7, 279.9 |

First opening: 3.1 % fewer instructions, 4.3 % fewer cycles, 2.4 % at one clock. In the second one "before" had 10 % more instructions in one
run (something of macOS's own), so it says nothing. In line with the scenes, and too few runs for more than that.

Code the Mac writes itself: 450 calls of functions made hot in three jsc at once, some thrown away and compiled again, give the same as
its interpreter and as another machine's V8; a 60 pictures a second film in Safari ran at 57-58 /s after 50 s. **Not ours**: reports named
ExcUserFault_nsattributedstringagent (EXC_GUARD, LIBSYSTEM 5) turn up when Safari opens. That is os_log_fault in ISIconManager's init when its
XPC call fails; 4 of 8 openings with the engine before this, 3 of 8 with it.

**Cycles go with the clock** (a wait for memory is more of them at 4.4 than at 3.8 GHz: 6 % in the web scene). Comparisons now fit
cycles = variant + slope * clock, one slope a scene; that brought the error of 3-4 runs from 2-3 % down to 0.3 %. Two scenes at once on the two fast
cores take half the time and have three times the error.

## What the time goes to, and what did not help (2026-12-22)

The measure since 12-22: `rb.sh`, two rounds of four apps from one kept desktop, seconds of each round; the same build gives 25.7 and 27.1 s (both rounds), so less than
5 % is not to be seen in two runs.

**Where the CPU waits** (Fold7, user cycles of the app while apps open): instructions a cycle 1.36; waiting for instructions 51 % of cycles (for memory 27 %, for the core itself,
that is mispredictions and taken branches, 21 %), waiting for data or units 14 %, of it memory 2 %. One instruction in five is a branch; 1.2 % of them mispredict, 1 % of returns. Table walks for
instructions are under way in 8.6 % of cycles, for data in 17 % (which hardly hurts: see the 2 %). The hottest 4,000 blocks are 8.8 guest instructions and
34.5 host words long, 65 % end in a conditional branch, 41 % of their words are TLB checks. 60 % of the time in translated code is the shared region's, 38 % the kernel's, 2 % programs'.
A quarter of it is in 323 blocks, half in 2,266, three quarters in 9,325: flat.

| switch | two runs, s | |
|---|---|---|
| defaults | 25.7, 27.1 | 335-345 Gcyc |
| HV_FALLTHRU=1 (a chained exit to the very next word is a NOP) | 27.8, 26.9 | no gain; 10-14 % of exits |
| HV_SUPERBLOCKS=1 (a block goes on past a conditional branch) | 29.2, 27.8 | slower: L1I misses 6.3 -> 7.4 per 1,000 (as it was then: see "Blocks that go on") |
| both | 27.7, 26.6 | no gain |
| HV_ITOUCH (a block prefetches its own line as data) | no difference | |
| a list of what ran, all translated before the guest runs | 29.6 | slower: the code in use lies among all that ever ran |
| the same list, a miss makes what followed last time (HV_WARM) | 26.5-28.5 | half the misses, no time |

**First launches with nothing translated** (`coldab.sh`: all translations thrown away before each launch, the switch in turn; three apps, two series of 18 launches, sum of the
three means): HV_WARM=0 11.85 and 12.22 s, HV_WARM=48 12.51 and 11.91 s. No difference. A run of 12.1 s for the whole job seen once with the list was not repeated.

**Starts** (`bb.sh`, throw-away disk, seconds until the login window): HV_WARM=0 16.6 and 14.2, HV_WARM=48 16.1 and 19.3. No gain here either, so the list is off by default, and then not written.
The same runs show where a start's time goes: after the password all four CPUs stay busy for more than 90 s (368 CPU s, every run the same).

**Who uses the CPUs in macOS meanwhile** (`psj.sh`: `ps` before and after each round): 28.5 CPU s in 27.6 s, WindowServer 5.6 of them, then tccd 1.4, BiomeAgent 1.4, runningboardd 1.1,
launchd 1.1, WindowManager 1.0, MenuBarAgent 1.0 and twenty more below 1 s. (The four apps are not in this, as they are gone at the end.) No single one to hold back.

**What the hot words are for** (`cls.py`, the 6,000 hottest blocks of the job, HV_MEMFAST on): 7.6 guest instructions become 27.3 host words: the work itself 10.5, TLB checks 10.3 (1.72 a block for
2.47 accesses, 6 words each), address sums 2.2, branches 2.1, the CPU struct 1.7. A third of the accesses are SP-based. Shorter checks, thought through and not built:
the tag as VA >> 14 (EOR with a shift) saves a word, but no longer sees an access that runs over the page's end, so only where the alignment is known (SP): 2 %. A table without tags, large enough
that a wrong entry points outside RAM and the host's MMU does the comparing, needs 3 words, but a miss is then a signal, and there are 500 K refills a second; with a test for empty entries 4 %.

**The block table was too small** (2026-12-22): 2^21 buckets for up to 8.4 million blocks, 3 to 5.2 blocks read a lookup, about 3.5 % of all samples. With 2^23: 1.4-1.6 a lookup; after a login
the engine's library went from 26.0 to 22.3 % of the samples, hv_ijc_resolve from 5.6 to 3.9 % (one run each; seconds not compared yet).

**The clock, again** (2026-12-22). While apps open the CPUs ran at 2.45 GHz on average in one run (258 Gcyc in 105 CPU s), at 2.8-3.1 in three from a cooler start, whose limits were 2.9-3.5 GHz on average; 1.6-2.2 GHz is the limit in the
minutes after a login (skin 42), not while apps open. `clk.c` (n threads of mixed work, 30 s, the limit of the
second half, cores 0-5 / 6-7): 1 thread 3.07 / 3.56 GHz, 2: 2.75 / 2.86, 3: 2.54 / 2.52, 4: 2.38 / 2.41. The app that opens waits for one thread; the other three guest CPUs take its power. After a login 685 CPU s
in 195 s are spread over 403 kinds of process, none over 4 %. 
**Resting macOS's background threads does not pay** (HV_CALM, built, measured, taken out again; 2026-12-22). A guest CPU in a thread of priority <= 20 rested 3 ms after each ms while another ran one of 31 or
more (the thread is TPIDR_EL1, its five priority fields found by search: 0x1e4 in macOS 27.2). There is little to rest: counted at the 1 ms looks, the 100 s after a login are 58-87 % priority 31-46,
2-19 % 47 and up, 1-21 % 20 and below, 7-16 % kernel; while apps open 5-8 % are 20 and below (looks are more frequent when a CPU wakes, so rough). The rests came to 0-6 % of one CPU, and macOS had used
679 CPU s at 191 s after the start with them, 671 at 190 s without. What fills the CPUs after a login are ordinary daemons. With macOS's processes of priority <= 4 stopped altogether the job never ended.

**Where this day's work stands** (the job, two rounds of four apps, 3 runs each, alternating, kept translations not used): the build of the morning 13.2 + 12.3 = 25.5 s, today's defaults 12.8 + 11.9 = 24.7 s,
270 against 266 Gcyc: 3 %, within what equal runs differ by. Kept translations take another 12 % off the first round after a resume (measured before, below).

## Translations kept with a suspended state (HV_CODE_KEEP, core/codekeep.c, 2026-12-22)

A resumed Mac had nothing translated. Now `<state>.code` holds the code, the blocks, the chain slots and the pages' marks byte for byte, and a resume puts them back. For that every
address translated code can hold is the same in each process: the code region, the tables, guest RAM, ROM, the configuration window and the clock's page are mapped at fixed places
(codekeep.h, MAP_FIXED_NOREPLACE; if one is taken, all goes on as before and nothing is kept). Two traps, both found by a review and now in the tests:

- **every** HvRam counts, also the 1 MB configuration window, whose heap address changed and made each resume refuse the file;
- code made on a first start left out the counter's offset, as there was none. Resumed, the same code read a clock that was off by the time away. With fixed places the offset is always added.

The file is tied to its state (hash of memory and devices), the build, the knobs and the translator's switches, and is refused otherwise. It is not made with less than 3 GB free, and goes with its
state. To compare switches from one kept desktop, set HV_CODE_KEEP=0 on both sides: another knob refuses the file on one side only.

What it gives (Fold7, the four apps, three runs each way in turn, seconds):

| | round 1 (first launches after the resume) | round 2 |
|---|---|---|
| nothing kept | 14.6 14.7 13.9 (14.4) | 11.1 12.4 12.3 (11.9) |
| put back | 11.5 13.1 13.2 (12.6) | 12.5 13.6 11.7 (12.6) |

So first launches are as quick as later ones, 12 % less time, and no more than that: later ones gain nothing, with L1I misses at 8.4 per 1,000 instead of 6.5, as the code in use lies among all that
ever ran. 2.4 million blocks, 889 MB in the file, 0.6-0.7 s of a resume of 3.0 s. The memory itself is now read once and checked on the way (HvVmapple.ram_blank): without the translations a resume
takes 2.4 s instead of 2.9.

## Films at 60 pictures a second (2026-12-22/23)

**The decoder** (devices/virtio_vt.c, android/host/vt_android.c). macOS's own driver for a paravirtual video decoder is offered the device it looks for (PCI 106b:1a03), and the phone's
MediaCodec decodes H.264 and HEVC behind it. Before, Safari decoded in translated code: a heavy 1080p60 film came at 53 pictures a second and went down with the clock, a light one froze now and then.
Decoded pictures go into the guest's own surfaces; the reply that gives surfaces back has to be a message of its own, or the player stops after its pool is used up.

**YouTube sends Safari VP9**, not H.264, and macOS decoded that on the guest's CPUs: all four full, WebKit processes at 96 % and 75 %. Since 2026-12-23 the device offers VP9 and AV1 too (8 bits 4:2:0,
c2.qti decoders); 1,962 VP9 frames, none dropped, for what the H.264 film takes. macOS asks for the decoders' limits (`dcap`) before it tells a page what it can play; unanswered, Safari said no to HEVC and
AV1. An av1C without its sequence header (ffmpeg writes one into a fragmented file made in one go) is refused, as it should be.

**Who works during a film** (guest `top`, % of one core, phone at 40-42 C): WindowServer 59-62, WebKit's GPU process 47, colorsync 10-14, kernel_task 9-11, the page's process 3-4; 57 % idle. On the host 0.4-0.6
of a core for each vCPU, display 0.13, GPU 0.12. A page that asks for a callback for every frame costs twice that; YouTube's does not. `spindump` (as root, 5 ms) shows both big ones spread thin over the
real work of a frame, with no place of ours that stands out. During it macOS's own page compressor took 0.6 of a core: the guest's 4 GB are full.

**The limit is heat.** Resumed at 38 C skin, the Fold7 is at 42 C and down to 1.36 GHz on all eight cores within half a minute of four busy vCPUs; at two busy cores it settles at 1.7-2.0 GHz. Judge a film
only from a cool phone, and note the limits next to the pictures (`lf2.sh` in the scratchpad records on the phone itself). `sched_setattr` with a utilization clamp is refused to apps on this phone
(EPERM), so a thread cannot ask for a lower clock.

**The build of 12-21 against today's, same phone, same steps** (2026-12-23; cold start on a throw-away disk, then quiet until load < 4 and skin <= 39.9, YouTube's 720p60 for 3 minutes; one run each).
The old build (no decoder for the guest) shows 22-52 pictures a second in the first minute and then stays at 27-31, evenly: YouTube has most likely gone down to its 30 fps film (not counted in that
build). Today's gets 55-61 pictures a second from YouTube all the time (counted at the decoder) and shows 53-57 from 52 s on at 1.0-1.2 GHz and 45 C. Work a picture shown, cores x clock: 76-80 million
cycles then, 53 now. Today's low points: 28-31/s at 10, 31 and 41 s (all four CPUs busy with the page), and 40-47/s at 135-166 s, when the phone reclaims memory (stall 10-20 %, 640-900 MB of the
app in zram; the old build stalls at the same time).

**YouTube from a cool phone** (Big Buck Bunny 60fps, resumed desktop, 2026-12-23), pictures a second on the screen: first 10 s 57, then 32-37 for twenty seconds while the page is still loading (all four
vCPUs full, pages coming back out of zram, the clock already down to 1.36 GHz), 54-62 from there on. Minutes three and four: 57-59 with at most three pictures in ten seconds later than 34 ms, at 45 C
skin and 1.0-1.3 GHz. So a film that has started holds; the start is what is left.

**210 MB for nothing after a resume** (2026-12-23). In five runs of five the picture broke down (0.4-31 /s) 32-47 s after YouTube was opened from a resumed desktop, and in the same five seconds 130-230 MB of
the app went into zram. `smt.sh` (smaps before and after): four areas of 64 MB, all there right after the resume, 10 MB of each in use a minute later: the branch-target caches. A fresh process has them as
untouched zero pages, 16 tables of 4 MB a CPU of which macOS fills three; hv_machine_reset_after_load wrote zeros to all of them. Now only the tables ever filled are cleared (ijc_tables_used), and of the
write hints only the CPUs' there are. Two runs since: app 190 MB smaller from the start, 217 and 223 MB in zram after a minute (272-400 before), the lowest five seconds after the page came up 31.6 and 46.5 /s
(0.4, 13.6, 22, 26, 28.5 before).
Three minutes of it, look-ahead by memory (see HV_AHEAD) in the same build: 53-56 /s from 31 s on, 58-59 from 83 s to the end at 1.2-1.45 GHz and 45 C, stall under 1.5 %, 212-316 MB in zram. The hole at
135-166 s (40-47 /s, stall 10-20 %, 640-900 MB in zram; a cold boot, not a resume) did not come. "Handed over 0 MB" is right, by the way: macOS's balloon driver never reads what it is asked for.

**Not the cause**: the guest's disk is read through the phone's page cache, so the same data could sit there twice. It does not: 51 MB of disk.img were cached during a film (`mincore`).

**What stopped films after that was memory, not speed.** VM 6-7 GB of 11.4: guest 4, translated code and its tables 2.4 with the 1280 MB region, GPU 0.7-1.4. When our own pages come back out of zram at
50 MB/s the picture stops for 0.2-1 s. MemAvailable says 0.9-1.2 GB all the while and PSI stays under 10 %; the process's **major faults** (/proc/self/stat, field 12) are the sign to go by. Two cures:

- metal2vulkan made a 16.6 MB image for each of a player's 24-40 surfaces and never drew from it. It is made at the first use that needs it: GPU memory +35 MB at the film's start, not +430.
- `hv_machine_shed`: with 8,000 major faults a second for two seconds, the segment filled longest ago goes, its memory at once, at most one in five seconds, down to two (HV_SHED_FAULTS).

| 1080p60 in Safari, cold boot, film three minutes after the login | given to the compositor | on the screen, 5 s each |
|---|---|---|
| 1280 MB region, before | 10-40 /s after a while, stalls 10-25 % | |
| HV_JIT_MB=640, before | 59.2 /s | 276 291 283 293 284 |
| 1280 MB, late images and shedding | 60.0 /s, none dropped | 272 291 288 293 |

The first 10 s or so, while Safari opens, are Safari's start and not the player's. Judge by SurfaceFlinger's timestats of the layer; `--latency` misses pictures.

**Launches and the background** (`la.js`, seconds until the window is there: Calculator, TextEdit, System Settings, Activity Monitor)

| | |
|---|---|
| 4-6 min after a start (guest load 85-500) | 4.4-6.3, 3.2-4.6, 7.3-9.5, 3.9-4.6 |
| 12 min after (load 3-5) | 2.7, 2.3, 3.4-4.2, 2.8-3.2 |
| resumed calm desktop, translations not kept, third round | 3.3, 2.3, 5.1, 3.0 |

macOS works through its list for more than ten minutes after each start. Nothing in the engine gains as much as starting from a calm suspended desktop. Without effect: the Dock's and the windows'
animations switched off. colorsync's steady 6-14 % of a core was ours after all: every start before the fixed display UUID (pvg_lite.c) left
a record in the guest's `/Library/Caches/ColorSync/com.apple.colorsync.devices`, 130 of them on the test Mac, and WindowServer asks for the display's profile every two or three seconds. With that cache
deleted (as root; macOS makes it again at once: 65,871 -> 808 bytes) it takes 0.1 %. Macs made with the releases up to 0.1.5.3 have such a cache; new ones do not.

**The first minutes after a start, on a disk that keeps its changes** (`bootload.sh`: the VM's CPU time every 5 s, macOS's `ps` every two minutes; Fold7, cool, 2026-12-24; answers the open question of
phase 0). From the login window on: 400 % for 150 s, 150-400 % until 220-245 s, then 30-60 % with my command loop running. About 770 CPU seconds in all, at 2.0 GHz, which is the power limit. With the overlay it is over
ten minutes, every time, because the finished work is thrown away. There is no one culprit: 400 kinds of process; the largest are Siri AI 53 s, launchd 27, WindowServer 24, siriactionsd 19, mobileassetd 16,
corespotlightd 16, softwareupdated 14. **Without effect**: the Siri icon off, the desktop's widgets hidden, no automatic download of updates (all three together, one start: 775 CPU seconds after four minutes
instead of 769, and the same processes ran, Siri and the widgets' too). So nothing for `/.henge/lighten` here; a resume from a suspended Mac is what avoids these minutes.

**Two sound devices** (2026-12-24). macOS starts all streams of a virtio-snd device together: with speaker and microphone in one, the phone's microphone was open whenever macOS played a sound (Android's green
sign). Now they are two devices with one stream each (`HV_VSND_OUT`, `HV_VSND_IN`), as in Apple's own Virtualization sample; the microphone comes last on the bus, so the others keep their slots. Checked on
27.2: a beep opens the output only, the Sound settings' input tab opens the microphone and its level moves, closing it ends it. A state saved with the one device still loads (its config says two streams) and
stays so until macOS starts afresh. The app asks for Android's permission only when something first records; until it is given the guest hears silence, then the microphone (`rx_retry`).
