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

**The measure: opening apps** (2026-12-20). A script in the Mac opens Calculator, TextEdit, System Settings and Activity Monitor and takes the seconds until the
window is there. Settings are switched live in one boot, in the order A B B A, 3 rounds each, the first round of each left out (the switch empties the code
region). Sums of the four means are 13-20 s; one pair of runs is good to about 10 %, so repeat anything closer than that.

| switch | off | on | |
|---|---|---|---|
| HV_COLD_SMALL (cold parts in side tables) | 16.4 s | 13.7 s | -16 %, 4 values an app; to be repeated |
| HV_AFFINITY=1 / 2 (guest CPUs off the two fastest cores) | 17.8 s | 19.9 / 19.5 s | slower: the six other cores clock higher (2.7-2.9 against 2.0-2.6 GHz) but do less a cycle (IPC 0.95-1.14 against 1.25-1.57) |
| HV_AFFINITY=3 (guest CPUs 0 and 1 on the two fastest) | 17.8 s | 16.4 s | within the noise; left at 0 |

The guest's CPU threads wander between the two clusters (no shared L2) every few seconds.

**The hot tier** (HV_HOT_TIER, branch hiramasa-hot, docs/HOT-TIER.md there): the blocks that run most are translated again into one dense region. First boot on
2026-12-20: macOS 27.2 reaches the login window in 16 s (20 s without it; one run each) and logs in. It held only 1,410 blocks, 0.4 MB, as a build saw just the last
~2,000 samples; being changed to collect all the time.
