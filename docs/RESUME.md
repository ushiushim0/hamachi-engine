# Saving the running Mac and resuming it: study (2026-12-20)

Nothing is built yet. Read from the code of this branch and of hayate-pvg, and measured on the Fold7 with macOS 27.2 (6 minutes after login, HV_DISK_OVERLAY=1).

## Measured
- Guest memory 3.76 GB (3,584 MiB). In RAM 2.46 GB, of it not all zero 2.39 GB; another 1.2 GB was swapped out and is not in the next lines. Count on ~3.5 GB.
- That 2.39 GB written to the app's storage (O_DIRECT, 4 threads, fsync) 1.53 s, 1.55 GB/s; read back 0.55 s, 4.34 GB/s. So ~2.5 s to save and ~1 s to load 3.5 GB.
  Read back right after the write: a cold read is not measured. zlib -1 makes it 31 % at 115 MB/s a core: smaller, but ~8 s on 4 cores.
- The GPU side holds 143 textures (~230 MB), 2 heaps (14 MB), 60 heap images (8 MB).
- The phone has 17 GB free: one saved state a Mac, removed when used.

## What has to be saved
| part | state | how |
|---|---|---|
| guest memory | 3.5 GB | non-zero pages to a file |
| CPUs | registers, timers, the GIC's CPU side | fields of HvCpu / HvGicCpu; TLBs, branch caches and translated code are made again |
| devices | GIC, virtio (blk, net, sound, input, balloon), xHCI, AES, PL011/031/061, PCIe, bdif | small plain structs (5,600 lines of code in all); wait for disk requests in flight first |
| graphics registers, task tables | HvPvgLite | plain arrays |
| GPU objects | hayate-pvg `Objects` | see below |
| network | libslirp's connections | dropped: the guest's connections break and are opened again |

## GPU: most of it comes back by itself
- The list of a task's objects and their descriptions lie in guest memory; `Objects::get` makes an object at its first use from its 12-byte entry. After a resume the
  table is empty and everything is made again when an exec names it. Surfaces the same, from their descriptor (`make_surface`).
- Not in guest memory, so to be saved beside it:
  1. The contents of private textures, heaps and heap images when the GPU's copy is the newer one (`guest_stale`/`host_valid`). The guest's pages for them need not be
     mapped, so `page_down` alone is not enough: read back into the file, keyed by (task, ref).
  2. Textures with no guest copy at all (tags 0x34, 0x14, 1), and the order of `heap_images`.
  3. Functions the guest released after making its pipelines (`graveyard`): a pipeline made again would lack them. The library bytes of every live pipeline have to be kept from
     the moment it is made (today they are dropped). This is the likeliest thing to go wrong.
  4. Per-object flags, the cursor, what is on the screen.
- Before saving: no exec in flight, all stamps given back.

## Traps
- **Disk**: a state belongs to the disk as it was. Resumed twice, or after a normal start in between, it destroys the guest's file system. Remove the state (and sync that) before the first
  instruction runs; refuse it if the disk image changed since.
- **Clock**: translated code reads the host's counter itself, and that starts at 0 when the phone restarts. Needs an offset in every reader; HV_VCLOCK's clock page is the place.
- Another version of the app, other settings (cores, memory, screen size): refuse, start normally.
- Pipelines are compiled again: the driver's pipeline cache decides how long the first frame takes. Not measured.
- The saved memory holds whatever the Mac had in memory: app-private storage only, left out of backups.

## Order of work
1. CPUs, devices and memory in one process: stop, save, wipe, load, go on (no GPU).  2. The same in a new process, after a phone restart too (clock).
3. GPU objects; check the screen before and after by picture.  4. The app: save on leaving or by a button, resume at start, fall back to a normal start.
Give up, or fall back to "the window server starts again", if 3 cannot be made reliable.
Alternative without 3: none found that keeps the windows.

## Hardware virtualization on this phone (asked by the user)
`/apex/com.android.virt/bin/vm info`: "Only protected VMs are supported", OS list microdroid only, no /dev/kvm; /dev/gunyah refused to the app and to adb by SELinux. MANAGE_/USE_CUSTOM_VIRTUAL_MACHINE
can be granted over adb, but lead to that same service. Protected means the host cannot see the guest's memory, which our graphics and devices need.

## State of the work (2026-12-20)

Works on the Fold7 with macOS 27.2 on a throw-away disk (`HV_DISK_OVERLAY=1`): saved, the app killed, resumed in a new process, used (keyboard, Terminal, internet, clock right), saved and resumed a
second time; the screen before and after is the same picture. 3.4 GB: 2.3-2.9 s to save, 2.1-2.9 s to read back, the desktop 3-4 s after the app starts.

- CPUs, devices, memory, disk identity: host/state.c. The GPU's part: hayate crates/hayate-pvg/src/state.rs (display surfaces into their guest pages; 7 textures and heaps of 1 MB in all; up to 377 released functions, 3 MB).
- The engine's way in: hv_vm_suspend (saves, then stays stopped: the process ends; runs on when saving failed) and hv_vm_resume before hv_vm_start (host/vm.h). JNI: Native.suspend(), states
  RESUMING/SUSPENDING/SUSPENDED, Native.resumed(). The file is `suspended.state` in the Mac's folder; Native.start uses it up by itself, on a thread of its own.
- Decided by the user (2026-12-20): suspended by a button only, never by itself on leaving the app.
- The app: Suspend in the running Mac's menu; Home shows "Suspended" and Resume; "Discard suspended state" in the Mac's settings. `suspended.info` holds the screen size, cores and memory it ran with:
  the resume uses those, whatever the settings say by now.

## What keeps a state from being used wrongly
- The disk is synced before its identity (size, time of the last write, 16 samples) is taken, and the machine never runs on after a successful save.
- Refused: another build of the library (its linker build id), cores, memory, screen size, a disk written to since, a throw-away disk's state on the real disk and the other way round, any checksum.
- A refused state is deleted before the Mac starts as usual, so it can never be tried later. A used one is renamed away before the guest's memory is touched.
- `.tmp.*` and `.consumed.*` of broken-off runs are removed at the next start.

- The calendar: the counter goes on where it stood, so macOS's clock was behind by the time away and stayed so (timed reads the right RTC and does nothing). host/state.c adds the time to XNU's
  clock_calend and the comm page's copy, found by their contents and checked against each other; if they are not exactly one, nothing is written. A menu clock shows it at its next minute.

## Tested on the Fold7 (2026-12-20, by the button's own code, on a throw-away disk unless said otherwise)
- 27.2: 2.7-3.7 s to save, 2.3-2.4 s to load, the desktop within about 3 s of the start; five times in a row in one session; in the middle of Spotlight; while afplay played (it played on); network after
  each; the clock 0.002 s off (sntp) after 86 s away.
- Ventura 13.0.1 at its login window: the same, calendar too.
- Another build: refused, "could not resume" shown, started as usual. A save that fails at its last step: said so, the Mac ran on.
- test_state: 163 checks, 0 failures.
- The real disk of the 27.2 test Mac: suspended twice in the middle of a loop writing and hashing 8 MB files (2.4-2.7 s to save, 2.9-3.9 s from the start to the desktop); the loop went on without a gap,
  every finished file matched its hash, again after a shutdown and a boot; diskutil verifyVolume found the system and Data volumes OK. A copy of the first state put back after the Mac had run on was
  refused ("the disk has changed since"), deleted, and the Mac started as usual.

Not tested: a phone restart in between; the screen folded or turned in between; hours or days away; phones with the Mac's memory on storage.
Not done: an update of the app makes a suspended Mac start as usual (unsaved work lost; Home says so beforehand); the state holds the guest's memory unencrypted in the app's private folder, as the disk is.
