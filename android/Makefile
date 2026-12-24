# Henge for Android (arm64): the engine, its tests and the hengevm command-line
# tool, built with the Android NDK. Run from the repository root:
#   make -f android/Makefile NDK=/path/to/android-ndk            (engine, tests, hengevm)
#   make -f android/Makefile NDK=... restore                     (hengevm with the installer)
# Upstream's sources are used as they are; android/compat stands in for the Apple
# headers they include, and the assembly is turned from Mach-O into ELF.

NDK ?= ../toolchain/android-ndk-r28c
API ?= 31
HOST_TAG ?= $(if $(filter Windows_NT,$(OS)),windows-x86_64,$(shell uname -s | tr A-Z a-z)-x86_64)
LLVM = $(NDK)/toolchains/llvm/prebuilt/$(HOST_TAG)/bin
EXE = $(if $(filter Windows_NT,$(OS)),.exe,)
CC = $(LLVM)/clang$(EXE) --target=aarch64-linux-android$(API)
CXX = $(LLVM)/clang++$(EXE) --target=aarch64-linux-android$(API)
AR = $(LLVM)/llvm-ar$(EXE)
STRIP = $(LLVM)/llvm-strip$(EXE)

MAKEFLAGS += -r
# The app's library is built in its own tree, position-independent: make ... B=build/android-app PIC=1 app-lib
B ?= build/android
PIC ?= 0
PICFLAGS = $(if $(filter 1,$(PIC)),-fPIC,)
MBEDTLS = third_party/mbedtls
CFLAGS = -std=c11 -D_GNU_SOURCE -Wall -Wextra -O2 -g -Icore -Ihost -Idevices -Iandroid/compat -I$(MBEDTLS)/include \
         -include android/compat/apple_ext.h $(PICFLAGS)
# What ran how often in the quick test's scenes, for the compiler (android/quick.sh profile): the paths taken lie together,
# which spares instruction TLB misses above all. Only counts by function name; a function changed since is built as without.
PROFILE ?= $(wildcard android/engine.profdata)
CFLAGS += $(if $(PROFILE),-fprofile-instr-use=$(PROFILE) -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
ASFLAGS = -Wa,--noexecstack -I$(B)/gen $(PICFLAGS)
# The test programs are written for Apple's assembler, whose default CPU is an M1
# (PAC, LSE, DIT, ...). They also run natively here, so the CPU must have those too.
TEST_ASFLAGS = $(ASFLAGS) -mcpu=apple-m1
LDFLAGS = -Wl,-z,noexecstack -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1
LIBS = -lm -lmediandk

CORE = $(B)/core/classify.o $(B)/core/operands.o $(B)/core/translate.o $(B)/core/dispatch.o $(B)/core/mmu.o \
       $(B)/core/memop.o $(B)/core/exception.o $(B)/core/sysreg.o $(B)/core/machine.o $(B)/core/emulate.o $(B)/core/warm.o $(B)/core/codekeep.o
COMPAT_OBJ = $(B)/android/compat/compat.o $(B)/android/compat/dispatch.o
MBED_MIN = $(B)/mbedtls/aes.o $(B)/mbedtls/aesce.o $(B)/mbedtls/sha256.o $(B)/mbedtls/platform_util.o
COMPAT = $(COMPAT_OBJ) $(MBED_MIN)
HOST = $(B)/host/jit_region.o $(B)/gen/enter.o $(B)/host/disk.o
ENGINE_NOMBED = $(CORE) $(HOST) $(COMPAT_OBJ)
ENGINE = $(ENGINE_NOMBED) $(MBED_MIN)
DEV = $(B)/devices/pvg_lite.o $(B)/devices/gicv3.o $(B)/devices/timer.o $(B)/devices/pl011.o $(B)/devices/pl031.o \
      $(B)/devices/cfg.o $(B)/devices/bdif.o $(B)/devices/pcie.o $(B)/devices/virtio.o $(B)/devices/virtio_blk.o \
      $(B)/devices/virtio_net.o $(B)/devices/virtio_input.o $(B)/devices/virtio_snd.o $(B)/devices/virtio_usb.o \
      $(B)/devices/virtio_balloon.o $(B)/devices/virtio_vt.o $(B)/devices/xhci.o $(B)/devices/vmapple.o $(B)/devices/aes.o $(B)/devices/pl061.o \
      $(B)/host/state.o \
      $(B)/android/host/pvg_capture.o $(B)/android/host/vt_android.o $(B)/android/host/debug.o
VM = $(B)/host/vm.o $(B)/host/usb_host.o $(B)/android/host/audio_android.o $(B)/android/host/adpf.o $(B)/android/host/balloon_auto.o $(B)/android/host/diag.o
# The guest's network: NET=1 (the default) is user-mode NAT through libslirp (host/net_slirp.c, as on
# the Mac and iOS), built from android/third_party/libslirp with a small stand-in for the part of GLib
# it uses (android/third_party/glib-shim), and the guest's DNS through Android's resolver
# (android/host/dns_proxy_android.c). NET=0: no network (android/host/net_stub.c).
NET ?= 1
SLIRP_SRC = $(wildcard android/third_party/libslirp/*.c)
SLIRP_OBJ = $(patsubst android/third_party/libslirp/%.c,$(B)/slirp/%.o,$(SLIRP_SRC))
SLIRP_INC = -Iandroid/third_party/glib-shim -Iandroid/third_party/libslirp
ifeq ($(NET),1)
NETOBJ = $(B)/host/net_slirp.o $(B)/android/host/dns_proxy_android.o $(B)/slirp/glib_shim.o $(SLIRP_OBJ)
NET_LIBS = -landroid
else
NETOBJ = $(B)/android/host/net_stub.o
NET_LIBS =
endif
# The GPU replayer: PVG_VK=1 links ../pvg-vk (Rust, Vulkan through metal2vulkan-runtime; build it first
# with cargo +stable build --target aarch64-linux-android --release in that directory). Without it
# the stub leaves pvg_lite completing every command itself, and nothing is drawn.
PVG_VK ?= 0
PVG_VK_LIB ?= ../pvg-vk/target/aarch64-linux-android/release/libpvg_vk.a
ifeq ($(PVG_VK),1)
GPU = $(PVG_VK_LIB)
GPU_LIBS = -ldl -llog -landroid
else
GPU = $(B)/android/host/pvg_stub.o
GPU_LIBS =
endif

TESTS = $(B)/test_classify $(B)/test_jit_region $(B)/test_operands $(B)/test_emulate $(B)/test_jit $(B)/test_mem \
        $(B)/test_mmu $(B)/test_ahead $(B)/test_memfast $(B)/test_exc $(B)/test_devices $(B)/test_xhci $(B)/test_vt $(B)/test_state

all: $(TESTS) $(B)/hengevm

# ---- Assembly: Mach-O to ELF ----
$(B)/gen/%.S: host/%.S android/tools/macho2elf.sh
	@mkdir -p $(dir $@)
	sh android/tools/macho2elf.sh $< $@
$(B)/gen/%.S: tests/%.S android/tools/macho2elf.sh
	@mkdir -p $(dir $@)
	sh android/tools/macho2elf.sh $< $@
$(B)/gen/%.s: tests/%.s android/tools/macho2elf.sh
	@mkdir -p $(dir $@)
	sh android/tools/macho2elf.sh $< $@
$(B)/gen/%.h: tests/%.h android/tools/macho2elf.sh
	@mkdir -p $(dir $@)
	sh android/tools/macho2elf.sh $< $@
$(B)/gen/enter.o: $(B)/gen/enter.S
	$(CC) $(ASFLAGS) -c $< -o $@
$(B)/gen/%.o: $(B)/gen/%.S $(B)/gen/harness.h
	$(CC) $(TEST_ASFLAGS) -c $< -o $@
$(B)/gen/%.o: $(B)/gen/%.s
	$(CC) $(TEST_ASFLAGS) -c $< -o $@

# ---- C ----
# mmu.c: no SIMD (hv_tlb_refill runs with the guest's SIMD registers live).
$(B)/core/mmu.o: core/mmu.c core/*.h host/*.h $(PROFILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -mgeneral-regs-only -c $< -o $@
$(B)/%.o: %.c core/*.h host/*.h devices/*.h android/compat/*.h $(PROFILE)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/host/net_slirp.o: host/net_slirp.c host/*.h core/*.h devices/*.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(SLIRP_INC) -c $< -o $@
$(B)/slirp/%.o: android/third_party/libslirp/%.c android/third_party/libslirp/*.h android/third_party/glib-shim/glib.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O2 -g -w $(PICFLAGS) $(SLIRP_INC) -DBUILDING_LIBSLIRP '-DG_LOG_DOMAIN="Slirp"' -c $< -o $@
$(B)/slirp/glib_shim.o: android/third_party/glib-shim/glib_shim.c android/third_party/glib-shim/glib.h
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O2 -g -Wall $(PICFLAGS) $(SLIRP_INC) -c $< -o $@
$(B)/mbedtls/%.o: $(MBEDTLS)/library/%.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -w $(PICFLAGS) -I$(MBEDTLS)/include -I$(MBEDTLS)/library -c $< -o $@

# ---- Programs ----
# hengevm links the restore stack (android/build_restore.sh), which has all of mbedtls.
RESTORE_LIBS = $(B)/libhengerestore.a $(B)/libzip.a
$(B)/libzip.a: $(B)/libhengerestore.a ; # one run of the script makes both
$(B)/libhengerestore.a: android/build_restore.sh android/host/curl_shim_android.c host/install.c host/libusb_shim.c host/usb_host.h devices/virtio_usb.h devices/virtio.h
	NDK="$(abspath $(NDK))" BUILD="$(abspath $(B))" PIC=$(PIC) bash android/build_restore.sh
LZFSE = $(B)/lzfse/lzfse_decode.o $(B)/lzfse/lzfse_decode_base.o $(B)/lzfse/lzfse_fse.o $(B)/lzfse/lzvn_decode_base.o
$(B)/lzfse/%.o: android/third_party/lzfse/%.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -w $(PICFLAGS) -c $< -o $@
$(B)/android/host/rom.o: android/host/rom.c android/host/rom.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ithird_party/curl_include -Iandroid/third_party/lzfse -c $< -o $@
$(B)/android/host/download.o: android/host/download.c android/host/download.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ithird_party/curl_include -c $< -o $@
$(B)/hengevm: android/host/main_android.c $(ENGINE_NOMBED) $(DEV) $(GPU) $(VM) $(NETOBJ) $(B)/android/host/machine.o $(B)/android/host/rom.o $(B)/android/host/download.o $(LZFSE) $(RESTORE_LIBS)
	$(CC) $(CFLAGS) -Iandroid/host -DHENGE_RESTORE $(LDFLAGS) $^ $(LIBS) $(GPU_LIBS) $(NET_LIBS) -laaudio -lz -o $@

# The app's library (android/app, dev.henge.android): the engine, its devices and the Vulkan
# replayer, with the JNI glue in place of the command-line tool, and the installer (the restore stack,
# built position-independent in $(B) by android/build_restore.sh).
#   make -f android/Makefile NDK=... PVG_VK=1 app-lib
APP_LIB = $(B)/libhenge.so
$(APP_LIB): android/app/jni/henge_jni.c $(ENGINE_NOMBED) $(DEV) $(GPU) $(VM) $(NETOBJ) $(B)/android/host/machine.o $(B)/android/host/rom.o $(B)/android/host/download.o $(LZFSE) $(RESTORE_LIBS)
	$(CC) $(CFLAGS) -Iandroid/host -DHENGE_RESTORE -shared -fPIC $(LDFLAGS) -Wl,--no-undefined -Wl,-Bsymbolic $^ $(LIBS) $(GPU_LIBS) $(NET_LIBS) -laaudio -lz -landroid -llog -o $@
app-lib: $(APP_LIB)

# The Hayate app's library (dev.hayate.android): Henge's engine behind Hayate's Native calls, with
# Hayate's GPU replayer (PVG_VK_LIB=.../hayate/target/aarch64-linux-android/release/libpvg_vk.a).
#   make -f android/Makefile NDK=... B=build/android-app PIC=1 PVG_VK=1 PVG_VK_LIB=... hayate-lib
HAYATE_LIB = $(B)/libhayate.so
$(HAYATE_LIB): android/app/jni/hayate_jni.c $(ENGINE_NOMBED) $(DEV) $(GPU) $(VM) $(NETOBJ) $(B)/android/host/machine.o $(B)/android/host/rom.o $(B)/android/host/download.o $(LZFSE) $(RESTORE_LIBS)
	$(CC) $(CFLAGS) -Iandroid/host -DHENGE_RESTORE -shared -fPIC $(LDFLAGS) -Wl,--no-undefined -Wl,-Bsymbolic $^ $(LIBS) $(GPU_LIBS) $(NET_LIBS) -laaudio -lz -landroid -llog -o $@
hayate-lib: $(HAYATE_LIB) $(B)/libhook_impl.so $(B)/libmain_hook.so $(B)/libfile_redirect_hook.so $(B)/libhayate_vk_shim.so

# ---- External GPU Driver Support (libadrenotools + Vulkan loader shim) ----
ADRENO = android/third_party/libadrenotools
LNS = $(ADRENO)/lib/linkernsbypass
ADRENO_CXXFLAGS = -std=c++20 -O2 -fPIC -fvisibility=hidden -Wall -Wextra -I$(ADRENO)/include -I$(ADRENO) -I$(LNS)
ADRENO_LDFLAGS = $(LDFLAGS) -static-libstdc++

$(B)/adrenotools/android_linker_ns.o: $(LNS)/android_linker_ns.cpp $(LNS)/android_linker_ns.h
	@mkdir -p $(dir $@)
	$(CXX) $(ADRENO_CXXFLAGS) -c $< -o $@
$(B)/adrenotools/elf_soname_patcher.o: $(LNS)/elf_soname_patcher.cpp $(LNS)/elf_soname_patcher.h
	@mkdir -p $(dir $@)
	$(CXX) $(ADRENO_CXXFLAGS) -c $< -o $@
$(B)/adrenotools/driver.o: $(ADRENO)/src/driver.cpp $(ADRENO)/include/adrenotools/driver.h
	@mkdir -p $(dir $@)
	$(CXX) $(ADRENO_CXXFLAGS) -c $< -o $@
$(B)/adrenotools/bcenabler.o: $(ADRENO)/src/bcenabler.cpp $(ADRENO)/include/adrenotools/bcenabler.h
	@mkdir -p $(dir $@)
	$(CXX) $(ADRENO_CXXFLAGS) -c $< -o $@
$(B)/adrenotools/hook_impl.o: $(ADRENO)/src/hook/hook_impl.cpp $(ADRENO)/src/hook/hook_impl.h $(ADRENO)/src/hook/hook_impl_params.h
	@mkdir -p $(dir $@)
	$(CXX) $(ADRENO_CXXFLAGS) -c $< -o $@

$(B)/libhook_impl.so: $(B)/adrenotools/hook_impl.o $(B)/adrenotools/android_linker_ns.o $(B)/adrenotools/elf_soname_patcher.o
	$(CXX) -shared -fPIC $(ADRENO_LDFLAGS) -Wl,-soname,libhook_impl.so $^ -landroid -ldl -llog -o $@

$(B)/libmain_hook.so: $(ADRENO)/src/hook/main_hook.c $(B)/libhook_impl.so
	$(CC) -O2 -fPIC -fvisibility=hidden -Wall -Wextra -shared $(LDFLAGS) -Wl,-z,global -Wl,-soname,libmain_hook.so $< -L$(B) -lhook_impl -ldl -o $@

$(B)/libfile_redirect_hook.so: $(ADRENO)/src/hook/file_redirect_hook.c $(B)/libhook_impl.so
	$(CC) -O2 -fPIC -fvisibility=hidden -Wall -Wextra -shared $(LDFLAGS) -Wl,-z,global -Wl,-soname,libfile_redirect_hook.so $< -L$(B) -lhook_impl -ldl -o $@

$(B)/libhayate_vk_shim.so: android/host/vk_shim_android.c $(B)/adrenotools/driver.o $(B)/adrenotools/bcenabler.o $(B)/adrenotools/android_linker_ns.o $(B)/adrenotools/elf_soname_patcher.o
	$(CXX) -shared -fPIC $(ADRENO_LDFLAGS) -Wl,-soname,libhayate_vk_shim.so -I$(ADRENO)/include -x c $< -x none $(B)/adrenotools/driver.o $(B)/adrenotools/bcenabler.o $(B)/adrenotools/android_linker_ns.o $(B)/adrenotools/elf_soname_patcher.o -landroid -ldl -llog -o $@

$(B)/test_classify: tests/test_classify.c $(B)/gen/classify_cases.o $(B)/core/classify.o $(B)/core/operands.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@
$(B)/test_jit_region: tests/test_jit_region.c $(B)/host/jit_region.o $(COMPAT)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@
$(B)/test_operands: tests/test_operands.c $(B)/gen/operand_cases.o $(B)/core/operands.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@
# The hardware's results for android/host/diag.c: run on a CPU that has every emulated instruction,
# its output becomes android/host/emul_golden.h.
$(B)/gen_emul_golden: tests/gen_emul_golden.c tests/emulate_cases.h android/host/emul_vectors.h $(B)/core/emulate.o
	$(CC) $(CFLAGS) -Itests -Iandroid/host $(LDFLAGS) tests/gen_emul_golden.c $(B)/core/emulate.o -o $@

$(B)/android/host/diag.o: android/host/emul_vectors.h android/host/emul_golden.h

$(B)/test_emulate: tests/test_emulate.c tests/emulate_cases.h $(B)/core/emulate.o
	$(CC) $(CFLAGS) -Itests $(LDFLAGS) tests/test_emulate.c $(B)/core/emulate.o -o $@
$(B)/test_mmu: tests/test_mmu.c $(ENGINE)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LIBS) -o $@
$(B)/test_ahead: tests/test_ahead.c $(ENGINE)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LIBS) -o $@
$(B)/test_memfast: tests/test_memfast.c $(ENGINE)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LIBS) -o $@
$(B)/test_devices: tests/test_devices.c $(B)/gen/devices_programs.o $(B)/gen/harness.o $(ENGINE) $(filter-out $(B)/android/host/debug.o,$(DEV)) $(B)/android/host/pvg_stub.o $(B)/android/host/net_stub.o
	$(CC) $(CFLAGS) -Itests $(LDFLAGS) $^ $(LIBS) -o $@
$(B)/test_state: tests/test_state.c $(ENGINE) $(filter-out $(B)/android/host/debug.o,$(DEV)) $(B)/android/host/pvg_stub.o $(B)/android/host/net_stub.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LIBS) -o $@
# Pieces of a real macOS run, replayed in seconds (it includes host/state.c).
$(B)/scene: tests/scene.c host/state.c $(ENGINE) $(filter-out $(B)/android/host/debug.o $(B)/host/state.o,$(DEV)) $(B)/android/host/pvg_stub.o $(B)/android/host/net_stub.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(filter-out host/state.c,$^) $(LIBS) -o $@
# What joining blocks could gain, counted on a scene (CC="... -DHV_STUDY", a B of its own).
$(B)/regions: tests/regions.c host/state.c $(ENGINE) $(filter-out $(B)/android/host/debug.o $(B)/host/state.o,$(DEV)) $(B)/android/host/pvg_stub.o $(B)/android/host/net_stub.o
	$(CC) $(CFLAGS) $(LDFLAGS) $(filter-out host/state.c,$^) $(LIBS) -o $@
$(B)/test_xhci: tests/test_xhci.c devices/xhci.c $(COMPAT)
	$(CC) $(CFLAGS) $(LDFLAGS) tests/test_xhci.c $(COMPAT) $(LIBS) -o $@
# Its own decoder instead of the phone's.
$(B)/test_vt: tests/test_vt.c $(ENGINE) $(filter-out $(B)/android/host/debug.o $(B)/android/host/vt_android.o,$(DEV)) $(B)/android/host/pvg_stub.o $(B)/android/host/net_stub.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LIBS) -o $@
$(B)/test_%: tests/test_%.c $(B)/gen/%_programs.o $(B)/gen/harness.o $(ENGINE)
	$(CC) $(CFLAGS) -Itests $(LDFLAGS) $^ $(LIBS) -o $@

# Objects the tests and tools share are not intermediate: keep them.
.SECONDARY:

clean:
	rm -rf $(B)

.PHONY: all clean app-lib hayate-lib
