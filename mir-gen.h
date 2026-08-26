/* This file is a part of MIR project.
   Copyright (C) 2018-2024 Vladimir Makarov <vmakarov.gcc@gmail.com>.
*/

#ifndef MIR_GEN_H

#define MIR_GEN_H

#include "mir.h"

#ifndef MIR_NO_GEN_DEBUG
#define MIR_NO_GEN_DEBUG 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

extern void MIR_gen_init (MIR_context_t ctx);
extern void MIR_gen_set_debug_file (MIR_context_t ctx, FILE *f);
extern void MIR_gen_set_debug_level (MIR_context_t ctx, int debug_level);
extern void MIR_gen_set_save_relocs (MIR_context_t ctx, unsigned int level);
extern void MIR_gen_set_optimize_level (MIR_context_t ctx, unsigned int level);
extern void *MIR_gen (MIR_context_t ctx, MIR_item_t func_item);
/* After a MIR_link eager-gen (or a sequence of MIR_gen): total gen time
   plus the slowest functions.  Safe with f == NULL (no-op). */
extern void MIR_gen_dump_timing (FILE *f);
/* After MIR_gen of all funcs with save_relocs: module-level .mir.addrpool
   (PIC GOT-shaped slots).  bytes/relocs valid until MIR_gen_finish. */
extern void MIR_gen_get_addrpool (MIR_context_t ctx, const uint8_t **bytes, size_t *len,
                                 const MIR_code_reloc_t **out_relocs, size_t *nrelocs);
/* Symbol name used in func relocs for PC32 against the addrpool section. */
#define MIR_AOT_ADDRPOOL_NAME ".mir.addrpool"
extern void MIR_set_gen_interface (MIR_context_t ctx, MIR_item_t func_item);
extern void MIR_set_lazy_gen_interface (MIR_context_t ctx, MIR_item_t func_item);
extern void MIR_set_lazy_bb_gen_interface (MIR_context_t ctx, MIR_item_t func_item);
extern void MIR_gen_finish (MIR_context_t ctx);

#ifdef __cplusplus
}
#endif

#endif /* #ifndef MIR_GEN_H */
