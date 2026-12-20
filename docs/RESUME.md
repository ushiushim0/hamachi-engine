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
- Switches, testing only: HV_STATE=<file>, knob HV_STATE_SAVE=1, HV_STATE_LOAD=1. A state that does not fit is refused and macOS starts as always (seen once, by a bug since fixed).

Not done: the real disk (a state must never be used after the disk went on); sound playing while saved; Ventura; the engine's build id in the header is a constant, so a state of an older engine is not refused yet; left-over .tmp and
.consumed files; the state holds the guest's memory unencrypted, in the app's private folder; the app's side (when to save, the button, telling the user).
