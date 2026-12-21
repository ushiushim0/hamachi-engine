# hamachi-next: the next C engine

Hamachi ships two C engines from now on:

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
Next: a list of what was translated, kept per Mac and macOS build and translated again early after a start (boot to the
wallpaper and the settling of background work), keyed by page contents so an installer or another build just misses.
