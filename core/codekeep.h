/* codekeep.h - the translations of a suspended machine, kept with its state and put back as they were. */
#ifndef HENGEVM_CODEKEEP_H
#define HENGEVM_CODEKEEP_H

#include <stddef.h>
#include <stdint.h>

struct HvMachine;

/* Translated code names a few things by address: its own chain slots and cold tables, the guest's RAM, the bytes that say
   which pages hold code, the guest clock. With hv_fix_wanted set before the machine is made, all of those and the code
   itself are mapped at the same addresses in every run, so the bytes of one run are right in the next. An address that is
   taken leaves m->fix 0: the machine then runs as ever, only its translations cannot be kept. */
#define HV_FIX_JIT 0x2000000000ull /* the code (Android's processes have 39 bits; the runtime's heap is below 4 GB, libraries and stacks at the top) */
#define HV_FIX_TAB 0x2080000000ull /* the tables: within the 4 GB an ADRP in the code reaches */
#define HV_FIX_RAM 0x2800000000ull /* guest RAM */
#define HV_FIX_ROM 0x2700000000ull
#define HV_FIX_CFG 0x2710000000ull /* the configuration window, which is RAM to the guest */
extern int hv_fix_wanted;
/* mmap at that very address if it is free, or MAP_FAILED. */
void *hv_fix_map(uint64_t at, size_t bytes, int prot, int flags, int fd);

/* A machine's table of n entries of size bytes, all 0. keep: it is part of the translations (hv_code_save_begin). */
void *hv_tab_alloc(struct HvMachine *m, size_t n, size_t size, int keep);
void hv_tab_free_all(struct HvMachine *m);

/* All with every CPU stopped. key: 32 bytes that say which state of the guest's memory the code was made from, and by
   which build. Saving is in two steps, as the key is known only when the state is written, and the translations are best
   out of memory before that (hv_machine_drop_code). hv_code_load wants the machine freshly reset (hv_machine_reset_after_load), and leaves it so if it fails. */
typedef struct HvCodeSave HvCodeSave;
HvCodeSave *hv_code_save_begin(struct HvMachine *m, const char *path);  /* NULL: they cannot be kept */
int hv_code_save_end(HvCodeSave *s, const uint8_t key[32]);             /* key NULL: the state came to nothing, drop the file */
static inline int hv_code_save(struct HvMachine *m, const char *path, const uint8_t key[32]) {
    return hv_code_save_end(hv_code_save_begin(m, path), key);
}
int hv_code_load(struct HvMachine *m, const char *path, const uint8_t key[32]);

#endif
