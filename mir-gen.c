/* This file is a part of MIR project.
   Copyright (C) 2018-2024 Vladimir Makarov <vmakarov.gcc@gmail.com>.
*/

/* Optimization pipeline:
                                                          ---------------     ------------
           ----------     -----------     -----------    | Address       |   | Block      |
   MIR -->| Simplify |-->| Build CFG |-->| Build SSA |-->| Transformation|-->| Cloning    |
           ----------     -----------     -----------     ---------------     ------------
                                                                                   |
                                                                                   V
      ------------       ------------      ------------      ---------------------------
     |Dead Code   |     |Dead Store  |    | Copy       |    | Global Value Numbering,   |
     |Elimination |<--- |Elimination |<---| Propagation|<---| Constant Propagation,     |
      ------------       ------------      ------------     | Redundat Load Elimination |
           |                                                 ---------------------------
           V
      -----------     --------     -------     ------     ----                   -------
     | Loop      |   |Register|   | SSA   |   |Out of|   |Jump|    ---------    | Build |
     | Invariant |-->|Pressure|-->|Combine|-->|  SSA |-->|Opts|-->|Machinize|-->| Live  |
     | Motion    |   | Relief |    -------     ------     ----     ---------    | Info  |
      -----------     --------                                                   -------
                                                                                    |
                                                                                    V
                  --------                           ----------                  ---------
                 |Generate|    -----     -------    |Register  |    --------    |Build    |
     Machine <---|Machine |<--| DCE |<--|Combine|<--|Allocator |<--|Coalesce|<--|Register |
      Insns      | Insns  |    -----     -------     ----------     --------    |Conflicts|
                  --------	                                                 ---------

   Simplify: Lowering MIR (in mir.c).  Always.
   Build CGF: Building Control Flow Graph (basic blocks and CFG edges).  Always.
   Build SSA: Building Single Static Assignment Form by adding phi nodes and SSA edges
              (for -O2 and above).
   Address Transformation: Optional pass to remove or change ADDR insns (for -O2 and above).
   Block Cloning: Cloning insns and BBs to improve hot path optimization opportunities
                  (for -O2 and above).
   Global Value Numbering: Removing redundant insns through GVN.  This includes constant
                           propagation and redundant load eliminations (for -O2 and above).
   Copy Propagation: SSA copy propagation and removing redundant extension insns
                     (for -O2 and above).
   Dead store elimination: Removing redundant stores (for -O2 and above).
   Dead code elimination: Removing insns with unused outputs (for -O2 and above).
   Loop invariant motion (LICM): Moving invarinat insns out of loop (for -O2 and above).
   Pressure relief: Moving insns to decrease register pressure (for -O2 and above).
   SSA combine: Combining addresses and cmp and branch pairs (for -O2 and above).
   Out of SSA: Making conventional SSA and removing phi nodes and SSA edges (for -O2 and above).
   Jump optimizations: Different optimizations on jumps and branches (for -O2 and above).
   Machinize: Machine-dependent code (e.g. in mir-gen-x86_64.c)
              transforming MIR for calls ABI, 2-op insns, etc.  Always.
   Building Live Info: Calculating live in and live out for the basic blocks.  Always.
   Build Register Conflicts: Build conflict matrix for registers involved in moves.
                             It is used for register coalescing
   Coalesce: Aggressive register coalescing
   Register Allocator (RA): Priority-based linear scan RA (always) with live range splitting
                            (for -O2 and above).
   Combine: Code selection by merging data-depended insns into one (for -O1 and above).
   Dead code elimination (DCE): Removing insns with unused outputs (for -O1 and above).
   Generate machine insns: Machine-dependent code (e.g. in mir-gen-x86_64.c) creating
                           machine insns. Always.

   -O0 and -O1 are 2-3 times faster than -O2 but generate considerably slower code.

   Terminology:
   reg - MIR (pseudo-)register (their numbers are in MIR_OP_VAR and MIR_OP_VAR_MEM > MAX_HARD_REG)
   hard reg - MIR hard register (their numbers are in MIR_OP_VAR and MIR_OP_VAR_MEM
                                 and less or equal MAX_HARD_REG)
   var - pseudo and hard register (MIR_NON_VAR means no var)
   loc - hard register and stack locations (stack slot numbers start with MAX_HARD_REG + 1).

   Memory aliasing rules:

   * Memory has aliases and they are used for recognizing aliased memory

   * Memory has nloc attribute.  Memory with the same nloc always refer for the same memory
     although memory with different nloc still may refer for the same memory.  Memory with
     the same nloc has the same alias attributes

   * Memory found aliased with alias attributes can be recognized as non-aliased one by
     using alloca flags described below

   * Memory can have flags 'must alloca' and 'may alloca'.  'Must alloca' always goes
     with 'may alloca'.  'Must alloca' means that we guarantee memory can be allocated
     only alloca in the func. 'May alloca' means that it is not excluded that memory is
     allocated by alloca

   * Memory with 'must alloca' flag can have disp attribute.  We can define that
     'must alloca' memory refers the same memory using disp attribute

*/

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>

#include <assert.h>
#include "mir-alloc.h"
#include "real-time.h"
#ifndef _WIN32
#include <pthread.h>
#endif
#if !defined(_WIN32)
#include <sys/resource.h>
#endif

#define gen_assert(cond) assert (cond)

typedef struct gen_ctx *gen_ctx_t;

static void util_error (gen_ctx_t gen_ctx, const char *message);
static void varr_error (const char *message) { util_error (NULL, message); }

#define MIR_VARR_ERROR varr_error

#include "mir.h"
#include "mir-dlist.h"
#include "mir-bitmap.h"
#include "mir-htab.h"
#include "mir-hash.h"
#include "mir-gen.h"

/* Functions used by target dependent code: */
static MIR_alloc_t gen_alloc (gen_ctx_t gen_ctx);
static void *gen_malloc (gen_ctx_t gen_ctx, size_t size);
static void gen_free (gen_ctx_t gen_ctx, void *ptr);
static MIR_reg_t gen_new_temp_reg (gen_ctx_t gen_ctx, MIR_type_t type, MIR_func_t func);
static int gen_nested_loop_label_p (gen_ctx_t gen_ctx, MIR_insn_t insn);
static void set_label_disp (gen_ctx_t gen_ctx, MIR_insn_t insn, size_t disp);
static size_t get_label_disp (gen_ctx_t gen_ctx, MIR_insn_t insn);
static void create_new_bb_insns (gen_ctx_t gen_ctx, MIR_insn_t before, MIR_insn_t after,
                                 MIR_insn_t insn_for_bb);
static void gen_delete_insn (gen_ctx_t gen_ctx, MIR_insn_t insn);
static void gen_add_insn_before (gen_ctx_t gen_ctx, MIR_insn_t before, MIR_insn_t insn);
static void gen_add_insn_after (gen_ctx_t gen_ctx, MIR_insn_t after, MIR_insn_t insn);
static void setup_call_hard_reg_args (gen_ctx_t gen_ctx, MIR_insn_t call_insn, MIR_reg_t hard_reg);
static uint64_t get_ref_value (gen_ctx_t gen_ctx, const MIR_op_t *ref_op);
static void gen_setup_lrefs (gen_ctx_t gen_ctx, uint8_t *func_code);
static int64_t gen_int_log2 (int64_t i);

#define SWAP(v1, v2, temp) \
  do {                     \
    temp = v1;             \
    v1 = v2;               \
    v2 = temp;             \
  } while (0)

#ifndef MIR_GEN_CALL_TRACE
#define MIR_GEN_CALL_TRACE 0
#endif

#if MIR_NO_GEN_DEBUG
#define DEBUG(level, code)
#else
#define DEBUG(level, code)                                \
  {                                                       \
    if (debug_file != NULL && debug_level >= level) code; \
  }
#endif

/* Lightweight pass timing: MIR_GEN_PROFILE=1 prints per-pass ms + RSS to stderr.
   Use to find superlinear paths on huge functions (e.g. c2mir's check/gen). */
static int gen_profile_enabled (void) {
  static int inited, enabled;
  if (!inited) {
    const char *e = getenv ("MIR_GEN_PROFILE");
    enabled = e != NULL && e[0] != '\0' && e[0] != '0';
    inited = 1;
  }
  return enabled;
}

static long gen_profile_rss_kb (void) {
#if !defined(_WIN32)
  struct rusage ru;
  if (getrusage (RUSAGE_SELF, &ru) == 0) {
#if defined(__APPLE__)
    return (long) (ru.ru_maxrss / 1024);
#else
    return (long) ru.ru_maxrss;
#endif
  }
#endif
  return -1;
}

static void gen_profile_mark (const char *pass, double t0) {
  if (!gen_profile_enabled ()) return;
  fprintf (stderr, "  PROF %-28s %10.1f ms  rss=%ld KB\n", pass,
           (real_usec_time () - t0) / 1000.0, gen_profile_rss_kb ());
  fflush (stderr);
}

/* Always-on cheap accounting for classyc -v / b2obj: total gen time and
   the slowest functions (the inliner/RA canary).  Process-global; one
   MIR_gen_init per ClassyC/b2obj run. */
#define MIR_GEN_SLOW_N 8
static struct {
  char name[80];
  double ms;
  unsigned long insns;
} mir_gen_slow[MIR_GEN_SLOW_N];
static int mir_gen_slow_n;
static double mir_gen_total_ms;
static unsigned long mir_gen_nfuncs;

static void mir_gen_note (const char *name, double ms, unsigned long insns) {
  int i, j;

  mir_gen_total_ms += ms;
  mir_gen_nfuncs++;
  if (ms >= 50.0) {
    fprintf (stderr, "  [mir-gen] %s: %.0f ms, %lu insns\n", name != NULL ? name : "?", ms, insns);
    fflush (stderr);
  }
  if (mir_gen_slow_n < MIR_GEN_SLOW_N) {
    i = mir_gen_slow_n++;
  } else {
    i = 0;
    for (j = 1; j < MIR_GEN_SLOW_N; j++)
      if (mir_gen_slow[j].ms < mir_gen_slow[i].ms) i = j;
    if (ms <= mir_gen_slow[i].ms) return;
  }
  strncpy (mir_gen_slow[i].name, name != NULL ? name : "?", sizeof (mir_gen_slow[i].name) - 1);
  mir_gen_slow[i].name[sizeof (mir_gen_slow[i].name) - 1] = '\0';
  mir_gen_slow[i].ms = ms;
  mir_gen_slow[i].insns = insns;
}

void MIR_gen_dump_timing (FILE *f) {
  int order[MIR_GEN_SLOW_N], i, j, n;

  if (f == NULL) return;
  fprintf (f, "  MIR gen funcs=%lu total=%.0f msec\n", mir_gen_nfuncs, mir_gen_total_ms);
  n = mir_gen_slow_n;
  for (i = 0; i < n; i++) order[i] = i;
  for (i = 0; i < n; i++)
    for (j = i + 1; j < n; j++)
      if (mir_gen_slow[order[j]].ms > mir_gen_slow[order[i]].ms) {
        int t = order[i];
        order[i] = order[j];
        order[j] = t;
      }
  for (i = 0; i < n; i++)
    fprintf (f, "    MIR gen %-40s %8.1f ms  %lu insns\n", mir_gen_slow[order[i]].name,
             mir_gen_slow[order[i]].ms, mir_gen_slow[order[i]].insns);
}

static void gen_profile_ir_size (gen_ctx_t gen_ctx, const char *pass);

typedef struct func_cfg *func_cfg_t;

struct target_ctx;
struct data_flow_ctx;
struct ssa_ctx;
struct gvn_ctx;
struct lr_ctx;
struct coalesce_ctx;
struct ra_ctx;
struct combine_ctx;

typedef struct loop_node *loop_node_t;
DEF_VARR (loop_node_t);

typedef struct dead_var *dead_var_t;
DEF_DLIST_LINK (dead_var_t);

struct dead_var {
  MIR_reg_t var;
  DLIST_LINK (dead_var_t) dead_var_link;
};
DEF_DLIST (dead_var_t, dead_var_link);

typedef struct bb_insn *bb_insn_t;
DEF_VARR (bb_insn_t);

typedef struct target_bb_version *target_bb_version_t;
DEF_VARR (target_bb_version_t);

typedef void *void_ptr_t;
DEF_VARR (void_ptr_t);

typedef struct {
  unsigned char alloca_flag;
  unsigned char disp_def_p;    /* can be true only for MUST_ALLOCA */
  MIR_type_t type;             /* memory type */
  MIR_alias_t alias, nonalias; /* memory aliases */
  MIR_insn_t def_insn;         /* base def insn: its value + disp form address */
  int64_t disp;                /* defined only when disp_def_p, otherwise disp is unknown */
} mem_attr_t;

DEF_VARR (mem_attr_t);

typedef struct spot_attr {
  uint32_t spot, prop;
  MIR_op_t *mem_ref; /* ref for memory if the spot is memory, NULL otherwise */
} spot_attr_t;

DEF_VARR (spot_attr_t);

DEF_VARR (MIR_op_t);
DEF_VARR (MIR_insn_t);
DEF_VARR (uint8_t);
DEF_VARR (uint32_t);
DEF_VARR (uint64_t);

struct gen_ctx {
  MIR_context_t ctx;
#ifndef _WIN32
  /* Lazy generation (MIR_set_lazy_gen_interface / lazy BB) runs when a
     function or BB is first reached, on whatever thread reaches it.  The
     generator's state is per context, so one thread generates at a time. */
  pthread_mutex_t lazy_gen_lock;
#endif
  unsigned optimize_level; /* 0:fast gen; 1:RA+combiner; 2: +GVN/CCP (default); >=3: everything  */
  MIR_item_t curr_func_item;
#if !MIR_NO_GEN_DEBUG
  FILE *debug_file;
  int debug_level;
#endif
  VARR (void_ptr_t) * to_free;
  int addr_insn_p;    /* true if we have address insns in the input func */
  int jmpi_p;         /* true if the input func has indirect jumps (JMPI):
                         their successor edges cannot be split */
  bitmap_t tied_regs; /* regs tied to hard reg */
  bitmap_t addr_regs; /* regs in addr insns as 2nd op */
#if !MIR_NO_DBINFO
  bitmap_t debug_home_regs; /* -g: source-named regs forced to a stack home */
  bitmap_t debug_stale_regs; /* -g: source-named regs whose home misses writes */
  bitmap_t debug_var_regs;   /* -g: the source-named regs of the current func */
  bitmap_t debug_stale_frame; /* -g: indexes of frame dbvars that miss writes */
  VARR (uint64_t) * debug_def_counts; /* -g: writes of each source-named reg on entry */
  VARR (uint32_t) * debug_source_reg_cache; /* -g: reg -> source reg, MAX_HARD_REG = none */
#endif
  bitmap_t insn_to_consider, temp_bitmap, temp_bitmap2, temp_bitmap3;
  bitmap_t call_used_hard_regs[MIR_T_BOUND];
  bitmap_t func_used_hard_regs; /* before prolog: used hard regs except global var hard regs */
  func_cfg_t curr_cfg;
  uint32_t curr_bb_index, curr_loop_node_index;
  DLIST (dead_var_t) free_dead_vars;
  unsigned long long overall_bbs_num, overall_gen_bbs_num;
  struct target_ctx *target_ctx;
  struct data_flow_ctx *data_flow_ctx;
  struct ssa_ctx *ssa_ctx;
  struct gvn_ctx *gvn_ctx;
  struct lr_ctx *lr_ctx;
  struct coalesce_ctx *coalesce_ctx;
  struct ra_ctx *ra_ctx;
  struct combine_ctx *combine_ctx;
  VARR (MIR_op_t) * temp_ops;
  VARR (MIR_insn_t) * temp_insns, *temp_insns2;
  VARR (bb_insn_t) * temp_bb_insns, *temp_bb_insns2;
  VARR (loop_node_t) * loop_nodes, *queue_nodes, *loop_entries; /* used in building loop tree */
  /* true when alloca memory escapes by assigning alloca address to memory: */
  unsigned char full_escape_p;
  VARR (mem_attr_t) * mem_attrs; /* nloc (> 0) => mem attributes */
  int max_int_hard_regs, max_fp_hard_regs;
  /* Slots num for variables.  Some variable can take several slots and can be aligned. */
  size_t func_stack_slots_num;
  VARR (target_bb_version_t) * target_succ_bb_versions;
  VARR (void_ptr_t) * succ_bb_addrs;
  void *bb_wrapper;                /* to jump to lazy basic block generation */
  VARR (spot_attr_t) * spot2attr;  /* map: spot number -> spot_attr */
  VARR (spot_attr_t) * spot_attrs; /* spot attrs wit only non-zero properies */
  int gen_object_file;
  /* Module-level PIC address pool (x86-64 AOT): filled when gen_object_file. */
  VARR (uint8_t) * aot_addrpool;
  VARR (MIR_code_reloc_t) * aot_addrpool_relocs;
  VARR (uint64_t) * aot_pool_vals;   /* dedup key: value (0 when sym set) */
  VARR (void_ptr_t) * aot_pool_syms; /* dedup key: symbol or NULL */
  VARR (uint64_t) * aot_pool_offs;   /* actual byte offset of each slot in aot_addrpool */
};

#define optimize_level gen_ctx->optimize_level
#define curr_func_item gen_ctx->curr_func_item
#define debug_file gen_ctx->debug_file
#define debug_level gen_ctx->debug_level
#define to_free gen_ctx->to_free
#define addr_insn_p gen_ctx->addr_insn_p
#define jmpi_p gen_ctx->jmpi_p
#define tied_regs gen_ctx->tied_regs
#define addr_regs gen_ctx->addr_regs
#if !MIR_NO_DBINFO
#define debug_home_regs gen_ctx->debug_home_regs
#define debug_stale_regs gen_ctx->debug_stale_regs
#define debug_var_regs gen_ctx->debug_var_regs
#define debug_stale_frame gen_ctx->debug_stale_frame
#define debug_def_counts gen_ctx->debug_def_counts
#define debug_source_reg_cache gen_ctx->debug_source_reg_cache
#endif
#define insn_to_consider gen_ctx->insn_to_consider
#define temp_bitmap gen_ctx->temp_bitmap
#define temp_bitmap2 gen_ctx->temp_bitmap2
#define temp_bitmap3 gen_ctx->temp_bitmap3
#define call_used_hard_regs gen_ctx->call_used_hard_regs
#define func_used_hard_regs gen_ctx->func_used_hard_regs
#define curr_cfg gen_ctx->curr_cfg
#define curr_bb_index gen_ctx->curr_bb_index
#define curr_loop_node_index gen_ctx->curr_loop_node_index
#define full_escape_p gen_ctx->full_escape_p
#define mem_attrs gen_ctx->mem_attrs
#define free_dead_vars gen_ctx->free_dead_vars
#define overall_bbs_num gen_ctx->overall_bbs_num
#define overall_gen_bbs_num gen_ctx->overall_gen_bbs_num
#define temp_ops gen_ctx->temp_ops
#define temp_insns gen_ctx->temp_insns
#define temp_insns2 gen_ctx->temp_insns2
#define temp_bb_insns gen_ctx->temp_bb_insns
#define temp_bb_insns2 gen_ctx->temp_bb_insns2
#define loop_nodes gen_ctx->loop_nodes
#define queue_nodes gen_ctx->queue_nodes
#define loop_entries gen_ctx->loop_entries
#define max_int_hard_regs gen_ctx->max_int_hard_regs
#define max_fp_hard_regs gen_ctx->max_fp_hard_regs
#define func_stack_slots_num gen_ctx->func_stack_slots_num
#define target_succ_bb_versions gen_ctx->target_succ_bb_versions
#define succ_bb_addrs gen_ctx->succ_bb_addrs
#define bb_wrapper gen_ctx->bb_wrapper
#define spot_attrs gen_ctx->spot_attrs
#define spot2attr gen_ctx->spot2attr

#define LOOP_COST_FACTOR 5

typedef struct bb_version *bb_version_t;

struct func_or_bb {
  /* full_p is used only when func_p and means generation machine code for full func */
  char func_p, full_p;
  union {
    MIR_item_t func_item;
    bb_version_t bb_version;
  } u;
};

typedef struct func_or_bb func_or_bb_t;
DEF_VARR (func_or_bb_t);

static inline gen_ctx_t *gen_ctx_loc (MIR_context_t ctx) { return (gen_ctx_t *) ctx; }

DEF_VARR (int);
//DEF_VARR (MIR_code_reloc_t); // Moved to mir.h
/* uint8_t / uint64_t VARR defined above gen_ctx (AOT addrpool). */

#include "mir-gen-atomic.c"
#include "mir-gen-tls.c"

#if defined(__x86_64__) || defined(_M_AMD64)
#include "mir-gen-x86_64.c"
#elif defined(__aarch64__)
#include "mir-gen-aarch64.c"
#elif defined(__PPC64__)
#include "mir-gen-ppc64.c"
#elif defined(__s390x__)
#include "mir-gen-s390x.c"
#elif defined(__riscv)
#if __riscv_xlen != 64 || __riscv_flen < 64 || !__riscv_float_abi_double || !__riscv_mul \
  || !__riscv_div || !__riscv_compressed
#error "only 64-bit RISCV supported (at least rv64imafd)"
#endif
#if __riscv_flen == 128
#error "RISCV 128-bit floats (Q set) is not supported"
#endif
#include "mir-gen-riscv64.c"
#else
#error "undefined or unsupported generation target"
#endif

typedef struct bb_stub *bb_stub_t;
DEF_DLIST_LINK (bb_version_t);

struct bb_version {
  bb_stub_t bb_stub;
  DLIST_LINK (bb_version_t) bb_version_link;
  int call_p;
  void *addr; /* bb code address or generator creating and returning address */
  void *machine_code;
  struct target_bb_version target_data; /* data container for the target code */
  uint32_t n_attrs;
  spot_attr_t attrs[1];
};

/* Definition of double list of bb_version_t type elements */
DEF_DLIST (bb_version_t, bb_version_link);

struct bb_stub {
  DLIST (bb_version_t) bb_versions;
  MIR_item_t func_item;
  MIR_insn_t first_insn, last_insn;
};

static void MIR_NO_RETURN util_error (gen_ctx_t gen_ctx, const char *message) {
  (*MIR_get_error_func (gen_ctx->ctx)) (MIR_alloc_error, message);
}

#if defined(__clang__) || defined(__GNUC__)
static char machine_code_in_progress_marker;
static char call_addr_in_progress_marker;

static void *load_machine_code_atomic (MIR_func_t func) {
  return __atomic_load_n (&func->machine_code, __ATOMIC_ACQUIRE);
}

static void store_machine_code_atomic (MIR_func_t func, void *machine_code) {
  __atomic_store_n (&func->machine_code, machine_code, __ATOMIC_RELEASE);
}

static int claim_machine_code_generation_atomic (MIR_func_t func) {
  void *expected = NULL;

  return __atomic_compare_exchange_n (&func->machine_code, &expected, &machine_code_in_progress_marker,
                                      FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void *load_call_addr_atomic (MIR_func_t func) {
  return __atomic_load_n (&func->call_addr, __ATOMIC_ACQUIRE);
}

static void store_call_addr_atomic (MIR_func_t func, void *call_addr) {
  __atomic_store_n (&func->call_addr, call_addr, __ATOMIC_RELEASE);
}

static int claim_call_addr_generation_atomic (MIR_func_t func) {
  void *expected = NULL;

  return __atomic_compare_exchange_n (&func->call_addr, &expected, &call_addr_in_progress_marker,
                                      FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
#else
static char machine_code_in_progress_marker;
static char call_addr_in_progress_marker;

static void *load_machine_code_atomic (MIR_func_t func) { return func->machine_code; }

static void store_machine_code_atomic (MIR_func_t func, void *machine_code) {
  func->machine_code = machine_code;
}

static int claim_machine_code_generation_atomic (MIR_func_t func) {
  if (func->machine_code != NULL) return FALSE;
  func->machine_code = &machine_code_in_progress_marker;
  return TRUE;
}

static void *load_call_addr_atomic (MIR_func_t func) { return func->call_addr; }

static void store_call_addr_atomic (MIR_func_t func, void *call_addr) { func->call_addr = call_addr; }

static int claim_call_addr_generation_atomic (MIR_func_t func) {
  if (func->call_addr != NULL) return FALSE;
  func->call_addr = &call_addr_in_progress_marker;
  return TRUE;
}
#endif

static int machine_code_generation_in_progress_p (void *machine_code) {
  return machine_code == &machine_code_in_progress_marker;
}

static int call_addr_generation_in_progress_p (void *call_addr) {
  return call_addr == &call_addr_in_progress_marker;
}

static void *wait_for_machine_code_generation (MIR_func_t func) {
  void *machine_code;

  do {
    machine_code = load_machine_code_atomic (func);
  } while (machine_code_generation_in_progress_p (machine_code));
  return machine_code;
}

static void *wait_for_call_addr_generation (MIR_func_t func) {
  void *call_addr;

  do {
    call_addr = load_call_addr_atomic (func);
  } while (call_addr_generation_in_progress_p (call_addr));
  return call_addr;
}

static MIR_alloc_t gen_alloc (gen_ctx_t gen_ctx) {
  return MIR_get_alloc (gen_ctx->ctx);
}

static void *gen_malloc (gen_ctx_t gen_ctx, size_t size) {
  MIR_alloc_t alloc = MIR_get_alloc (gen_ctx->ctx);
  void *res = MIR_malloc (alloc, size);
  if (res == NULL) util_error (gen_ctx, "no memory");
  return res;
}

static void gen_free (gen_ctx_t gen_ctx, void *ptr) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_free (alloc, ptr);
}

static void *gen_malloc_and_mark_to_free (gen_ctx_t gen_ctx, size_t size) {
  void *res = gen_malloc (gen_ctx, size);
  VARR_PUSH (void_ptr_t, to_free, res);
  return res;
}

#define DEFAULT_INIT_BITMAP_BITS_NUM 256

typedef struct bb *bb_t;

DEF_DLIST_LINK (bb_t);

typedef struct insn_data *insn_data_t;

DEF_DLIST_LINK (bb_insn_t);

typedef struct edge *edge_t;

typedef edge_t in_edge_t;

typedef edge_t out_edge_t;

DEF_DLIST_LINK (in_edge_t);
DEF_DLIST_LINK (out_edge_t);

struct edge {
  bb_t src, dst;
  DLIST_LINK (in_edge_t) in_link;
  DLIST_LINK (out_edge_t) out_link;
  unsigned char fall_through_p, back_edge_p, flag1, flag2;
};

DEF_DLIST (in_edge_t, in_link);
DEF_DLIST (out_edge_t, out_link);

struct insn_data { /* used only for calls/labels in -O0 mode */
  bb_t bb;
  union {
    bitmap_t call_hard_reg_args; /* non-null for calls */
    size_t label_disp;           /* used for labels */
  } u;
};

#define MAY_ALLOCA 0x1
#define MUST_ALLOCA 0x2
struct bb_insn {
  MIR_insn_t insn;
  unsigned char gvn_val_const_p; /* true for int value, false otherwise */
  unsigned char alloca_flag;     /* true for value may and/or must be from alloca */
  uint32_t index, mem_index;
  int64_t gvn_val; /* used for GVN, it is negative index for non GVN expr insns */
  DLIST_LINK (bb_insn_t) bb_insn_link;
  bb_t bb;
  DLIST (dead_var_t) insn_dead_vars;
  bitmap_t call_hard_reg_args; /* non-null for calls */
  size_t label_disp;           /* for label */
};

DEF_DLIST (bb_insn_t, bb_insn_link);

struct bb {
  size_t index, pre, rpost, bfs; /* preorder, reverse post order, breadth first order */
  DLIST_LINK (bb_t) bb_link;
  DLIST (in_edge_t) in_edges;
  /* The out edges order: optional fall through bb, optional label bb,
     optional exit bb.  There is always at least one edge.  */
  DLIST (out_edge_t) out_edges;
  DLIST (bb_insn_t) bb_insns;
  unsigned char call_p;        /* used in mem avail calculation, true if there is a call in BB */
  unsigned char call_alloca_p; /* call/atomic in BB may clobber alloca (arg or escape) */
  unsigned char flag;          /* used in different calculation */
  unsigned char reachable_p;   /* reachable if its label is used as value */
  bitmap_t in, out, gen, kill; /* var bitmaps for different data flow problems */
  bitmap_t dom_in, dom_out;    /* additional var bitmaps */
  loop_node_t loop_node;
  int max_int_pressure, max_fp_pressure;
};

DEF_DLIST (bb_t, bb_link);

DEF_DLIST_LINK (loop_node_t);
DEF_DLIST_TYPE (loop_node_t);

struct loop_node {
  uint32_t index; /* if BB != NULL, it is index of BB */
  bb_t bb;        /* NULL for internal tree node  */
  loop_node_t entry;
  loop_node_t parent;
  union {                       /* used in LICM */
    loop_node_t preheader;      /* used for non-bb loop it is loop node of preheader bb */
    loop_node_t preheader_loop; /* used for preheader bb it is the loop node */
  } u;
  DLIST (loop_node_t) children;
  DLIST_LINK (loop_node_t) children_link;
  int max_int_pressure, max_fp_pressure;
};

DEF_DLIST_CODE (loop_node_t, children_link);

DEF_DLIST_LINK (func_cfg_t);

struct reg_info {
  long freq;
  /* The following members are defined and used only in RA */
  size_t live_length; /* # of program points where reg lives */
};

typedef struct reg_info reg_info_t;

DEF_VARR (reg_info_t);

typedef struct {
  int uns_p;
  union {
    int64_t i;
    uint64_t u;
  } u;
} const_t;

struct func_cfg {
  MIR_reg_t max_var;
  uint32_t curr_bb_insn_index;
  VARR (reg_info_t) * reg_info; /* regs */
  bitmap_t call_crossed_regs;
  DLIST (bb_t) bbs;
  loop_node_t root_loop_node;
};

static void init_dead_vars (gen_ctx_t gen_ctx) { DLIST_INIT (dead_var_t, free_dead_vars); }

static void free_dead_var (gen_ctx_t gen_ctx, dead_var_t dv) {
  DLIST_APPEND (dead_var_t, free_dead_vars, dv);
}

static dead_var_t get_dead_var (gen_ctx_t gen_ctx) {
  dead_var_t dv;

  if ((dv = DLIST_HEAD (dead_var_t, free_dead_vars)) == NULL)
    return gen_malloc (gen_ctx, sizeof (struct dead_var));
  DLIST_REMOVE (dead_var_t, free_dead_vars, dv);
  return dv;
}

static void finish_dead_vars (gen_ctx_t gen_ctx) {
  dead_var_t dv;

  while ((dv = DLIST_HEAD (dead_var_t, free_dead_vars)) != NULL) {
    DLIST_REMOVE (dead_var_t, free_dead_vars, dv);
    gen_free (gen_ctx, dv);
  }
}

static void add_bb_insn_dead_var (gen_ctx_t gen_ctx, bb_insn_t bb_insn, MIR_reg_t var) {
  dead_var_t dv;

  for (dv = DLIST_HEAD (dead_var_t, bb_insn->insn_dead_vars); dv != NULL;
       dv = DLIST_NEXT (dead_var_t, dv))
    if (dv->var == var) return;
  dv = get_dead_var (gen_ctx);
  dv->var = var;
  DLIST_APPEND (dead_var_t, bb_insn->insn_dead_vars, dv);
}

static dead_var_t find_bb_insn_dead_var (bb_insn_t bb_insn, MIR_reg_t var) {
  dead_var_t dv;

  for (dv = DLIST_HEAD (dead_var_t, bb_insn->insn_dead_vars); dv != NULL;
       dv = DLIST_NEXT (dead_var_t, dv))
    if (dv->var == var) return dv;
  return NULL;
}

static void clear_bb_insn_dead_vars (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  dead_var_t dv;

  while ((dv = DLIST_HEAD (dead_var_t, bb_insn->insn_dead_vars)) != NULL) {
    DLIST_REMOVE (dead_var_t, bb_insn->insn_dead_vars, dv);
    free_dead_var (gen_ctx, dv);
  }
}

static void remove_bb_insn_dead_var (gen_ctx_t gen_ctx, bb_insn_t bb_insn, MIR_reg_t var) {
  dead_var_t dv, next_dv;

  gen_assert (var != MIR_NON_VAR);
  for (dv = DLIST_HEAD (dead_var_t, bb_insn->insn_dead_vars); dv != NULL; dv = next_dv) {
    next_dv = DLIST_NEXT (dead_var_t, dv);
    if (dv->var != var) continue;
    DLIST_REMOVE (dead_var_t, bb_insn->insn_dead_vars, dv);
    free_dead_var (gen_ctx, dv);
  }
}

static void move_bb_insn_dead_vars (gen_ctx_t gen_ctx, bb_insn_t bb_insn, bb_insn_t from_bb_insn,
                                    int (*filter_p) (gen_ctx_t, bb_insn_t, MIR_reg_t)) {
  dead_var_t dv;

  while ((dv = DLIST_HEAD (dead_var_t, from_bb_insn->insn_dead_vars)) != NULL) {
    DLIST_REMOVE (dead_var_t, from_bb_insn->insn_dead_vars, dv);
    if (filter_p (gen_ctx, bb_insn, dv->var)) {
      DLIST_APPEND (dead_var_t, bb_insn->insn_dead_vars, dv);
    } else {
      free_dead_var (gen_ctx, dv);
    }
  }
}

static int insn_data_p (MIR_insn_t insn) {
  return insn->code == MIR_LABEL || MIR_call_code_p (insn->code);
}

static void setup_insn_data (gen_ctx_t gen_ctx, MIR_insn_t insn, bb_t bb) {
  insn_data_t insn_data;

  if (!insn_data_p (insn)) {
    insn->data = bb;
    return;
  }
  insn_data = insn->data = gen_malloc (gen_ctx, sizeof (struct insn_data));
  insn_data->bb = bb;
  insn_data->u.call_hard_reg_args = NULL;
}

static bb_t get_insn_data_bb (MIR_insn_t insn) {
  return insn_data_p (insn) ? ((insn_data_t) insn->data)->bb : (bb_t) insn->data;
}

static void delete_insn_data (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  insn_data_t insn_data = insn->data;

  if (insn_data == NULL || !insn_data_p (insn)) return;
  if (MIR_call_code_p (insn->code) && insn_data->u.call_hard_reg_args != NULL)
    bitmap_destroy (insn_data->u.call_hard_reg_args);
  gen_free (gen_ctx, insn_data);
}

static bb_insn_t create_bb_insn (gen_ctx_t gen_ctx, MIR_insn_t insn, bb_t bb) {
  bb_insn_t bb_insn = gen_malloc (gen_ctx, sizeof (struct bb_insn));
  MIR_alloc_t alloc = gen_alloc (gen_ctx);

  insn->data = bb_insn;
  bb_insn->bb = bb;
  bb_insn->insn = insn;
  bb_insn->gvn_val_const_p = FALSE;
  bb_insn->alloca_flag = insn->code == MIR_ALLOCA ? MAY_ALLOCA | MUST_ALLOCA : 0;
  bb_insn->call_hard_reg_args = NULL;
  gen_assert (curr_cfg->curr_bb_insn_index != (uint32_t) ~0ull);
  bb_insn->index = curr_cfg->curr_bb_insn_index++;
  bb_insn->mem_index = 0;
  bb_insn->gvn_val = bb_insn->index;
  DLIST_INIT (dead_var_t, bb_insn->insn_dead_vars);
  if (MIR_call_code_p (insn->code))
    bb_insn->call_hard_reg_args = bitmap_create2 (alloc, MAX_HARD_REG + 1);
  bb_insn->label_disp = 0;
  return bb_insn;
}

static bb_insn_t add_new_bb_insn (gen_ctx_t gen_ctx, MIR_insn_t insn, bb_t bb, int append_p) {
  bb_insn_t bb_insn = create_bb_insn (gen_ctx, insn, bb);

  if (append_p)
    DLIST_APPEND (bb_insn_t, bb->bb_insns, bb_insn);
  else
    DLIST_PREPEND (bb_insn_t, bb->bb_insns, bb_insn);
  return bb_insn;
}

static void delete_bb_insn (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  DLIST_REMOVE (bb_insn_t, bb_insn->bb->bb_insns, bb_insn);
  bb_insn->insn->data = NULL;
  clear_bb_insn_dead_vars (gen_ctx, bb_insn);
  if (bb_insn->call_hard_reg_args != NULL) bitmap_destroy (bb_insn->call_hard_reg_args);
  gen_free (gen_ctx, bb_insn);
}

static bb_t get_insn_bb (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  return optimize_level == 0 ? get_insn_data_bb (insn) : ((bb_insn_t) insn->data)->bb;
}

static void create_new_bb_insns (gen_ctx_t gen_ctx, MIR_insn_t before, MIR_insn_t after,
                                 MIR_insn_t insn_for_bb) {
  MIR_insn_t insn;
  bb_insn_t bb_insn, new_bb_insn;
  bb_t bb;

  /* Null insn_for_bb means it should be in the 1st block: skip entry and exit blocks: */
  bb = insn_for_bb == NULL ? DLIST_EL (bb_t, curr_cfg->bbs, 2) : get_insn_bb (gen_ctx, insn_for_bb);
  if (optimize_level == 0) {
    for (insn = (before == NULL ? DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns)
                                : DLIST_NEXT (MIR_insn_t, before));
         insn != after; insn = DLIST_NEXT (MIR_insn_t, insn))
      setup_insn_data (gen_ctx, insn, bb);
    return;
  }
  if (before != NULL && (bb_insn = before->data)->bb == bb) {
    for (insn = DLIST_NEXT (MIR_insn_t, before); insn != after;
         insn = DLIST_NEXT (MIR_insn_t, insn), bb_insn = new_bb_insn) {
      new_bb_insn = create_bb_insn (gen_ctx, insn, bb);
      DLIST_INSERT_AFTER (bb_insn_t, bb->bb_insns, bb_insn, new_bb_insn);
    }
  } else {
    gen_assert (after != NULL);
    bb_insn = after->data;
    insn = (before == NULL ? DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns)
                           : DLIST_NEXT (MIR_insn_t, before));
    for (; insn != after; insn = DLIST_NEXT (MIR_insn_t, insn)) {
      new_bb_insn = create_bb_insn (gen_ctx, insn, bb);
      if (bb == bb_insn->bb)
        DLIST_INSERT_BEFORE (bb_insn_t, bb->bb_insns, bb_insn, new_bb_insn);
      else
        DLIST_APPEND (bb_insn_t, bb->bb_insns, new_bb_insn);
    }
  }
}

static void gen_delete_insn (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  if (optimize_level == 0)
    delete_insn_data (gen_ctx, insn);
  else
    delete_bb_insn (gen_ctx, insn->data);
  MIR_remove_insn (gen_ctx->ctx, curr_func_item, insn);
}

static void gen_add_insn_before (gen_ctx_t gen_ctx, MIR_insn_t before, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t insn_for_bb = before;

  gen_assert (!MIR_any_branch_code_p (insn->code) && insn->code != MIR_LABEL);
  if (before->code == MIR_LABEL) {
    insn_for_bb = DLIST_PREV (MIR_insn_t, before);
    gen_assert (insn_for_bb == NULL || !MIR_any_branch_code_p (insn_for_bb->code));
  }
  MIR_insert_insn_before (ctx, curr_func_item, before, insn);
  create_new_bb_insns (gen_ctx, DLIST_PREV (MIR_insn_t, insn), before, insn_for_bb);
}

static void gen_add_insn_after (gen_ctx_t gen_ctx, MIR_insn_t after, MIR_insn_t insn) {
  MIR_insn_t insn_for_bb = after;

  gen_assert (insn->code != MIR_LABEL);
  if (MIR_any_branch_code_p (insn_for_bb->code)) insn_for_bb = DLIST_NEXT (MIR_insn_t, insn_for_bb);
  gen_assert (!MIR_any_branch_code_p (insn_for_bb->code));
  MIR_insert_insn_after (gen_ctx->ctx, curr_func_item, after, insn);
  create_new_bb_insns (gen_ctx, after, DLIST_NEXT (MIR_insn_t, insn), insn_for_bb);
}

static void gen_move_insn_before (gen_ctx_t gen_ctx, MIR_insn_t before, MIR_insn_t insn) {
  bb_insn_t bb_insn = insn->data, before_bb_insn = before->data;

  DLIST_REMOVE (MIR_insn_t, curr_func_item->u.func->insns, insn);
  MIR_insert_insn_before (gen_ctx->ctx, curr_func_item, before, insn);
  DLIST_REMOVE (bb_insn_t, bb_insn->bb->bb_insns, bb_insn);
  DLIST_INSERT_BEFORE (bb_insn_t, before_bb_insn->bb->bb_insns, before_bb_insn, bb_insn);
  bb_insn->bb = before_bb_insn->bb;
}

static void MIR_UNUSED setup_call_hard_reg_args (gen_ctx_t gen_ctx, MIR_insn_t call_insn,
                                                 MIR_reg_t hard_reg) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  insn_data_t insn_data;

  gen_assert (MIR_call_code_p (call_insn->code) && hard_reg <= MAX_HARD_REG);
  if (optimize_level != 0) {
    bitmap_set_bit_p (((bb_insn_t) call_insn->data)->call_hard_reg_args, hard_reg);
    return;
  }
  if ((insn_data = call_insn->data)->u.call_hard_reg_args == NULL)
    insn_data->u.call_hard_reg_args = (void *) bitmap_create2 (alloc, MAX_HARD_REG + 1);
  bitmap_set_bit_p (insn_data->u.call_hard_reg_args, hard_reg);
}

static int MIR_UNUSED gen_nested_loop_label_p (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  gen_assert (insn->code == MIR_LABEL);
  if (optimize_level <= 1) return FALSE;
  bb_t bb = get_insn_bb (gen_ctx, insn);
  if (bb->loop_node == NULL) return FALSE;
  loop_node_t node, parent = bb->loop_node->parent;
  if (parent->entry == NULL || parent->entry->bb != bb) return FALSE;
  for (node = DLIST_HEAD (loop_node_t, parent->children); node != NULL;
       node = DLIST_NEXT (loop_node_t, node))
    if (node->bb == NULL) return FALSE; /* subloop */
  return TRUE;
}

static void set_label_disp (gen_ctx_t gen_ctx, MIR_insn_t insn, size_t disp) {
  gen_assert (insn->code == MIR_LABEL);
  if (optimize_level == 0)
    ((insn_data_t) insn->data)->u.label_disp = disp;
  else
    ((bb_insn_t) insn->data)->label_disp = disp;
}
static size_t get_label_disp (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  gen_assert (insn->code == MIR_LABEL);
  return (optimize_level == 0 ? ((insn_data_t) insn->data)->u.label_disp
                              : ((bb_insn_t) insn->data)->label_disp);
}

static uint64_t get_ref_value (gen_ctx_t gen_ctx, const MIR_op_t *ref_op) {
  gen_assert (ref_op->mode == MIR_OP_REF);
  if (ref_op->u.ref->item_type == MIR_data_item && ref_op->u.ref->u.data->name != NULL
      && _MIR_reserved_ref_name_p (gen_ctx->ctx, ref_op->u.ref->u.data->name))
    return (uint64_t) ref_op->u.ref->u.data->u.els;
  return (uint64_t) ref_op->u.ref->addr;
}

static void gen_setup_lrefs (gen_ctx_t gen_ctx, uint8_t *func_code) {
  for (MIR_lref_data_t lref = curr_func_item->u.func->first_lref; lref != NULL;
       lref = lref->next) { /* set up lrefs */
    int64_t disp = (int64_t) get_label_disp (gen_ctx, lref->label) + lref->disp;
    *(void **) lref->load_addr
      = lref->label2 == NULL ? (void *) (func_code + disp)
                             : (void *) (disp - (int64_t) get_label_disp (gen_ctx, lref->label2));
  }
}

static void setup_used_hard_regs (gen_ctx_t gen_ctx, MIR_type_t type, MIR_reg_t hard_reg) {
  MIR_reg_t curr_hard_reg;
  int i, slots_num = target_locs_num (hard_reg, type);

  for (i = 0; i < slots_num; i++)
    if ((curr_hard_reg = target_nth_loc (hard_reg, type, i)) <= MAX_HARD_REG)
      bitmap_set_bit_p (func_used_hard_regs, curr_hard_reg);
}

static MIR_reg_t get_temp_hard_reg (MIR_type_t type, int first_p) {
  if (type == MIR_T_F) return first_p ? TEMP_FLOAT_HARD_REG1 : TEMP_FLOAT_HARD_REG2;
  if (type == MIR_T_D) return first_p ? TEMP_DOUBLE_HARD_REG1 : TEMP_DOUBLE_HARD_REG2;
  if (type == MIR_T_LD) return first_p ? TEMP_LDOUBLE_HARD_REG1 : TEMP_LDOUBLE_HARD_REG2;
  return first_p ? TEMP_INT_HARD_REG1 : TEMP_INT_HARD_REG2;
}

static bb_t create_bb (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  bb_t bb = gen_malloc (gen_ctx, sizeof (struct bb));
  MIR_alloc_t alloc = gen_alloc (gen_ctx);

  bb->pre = bb->rpost = bb->bfs = 0;
  bb->loop_node = NULL;
  DLIST_INIT (bb_insn_t, bb->bb_insns);
  DLIST_INIT (in_edge_t, bb->in_edges);
  DLIST_INIT (out_edge_t, bb->out_edges);
  bb->call_p = bb->call_alloca_p = bb->flag = bb->reachable_p = FALSE;
  bb->in = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  bb->out = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  bb->gen = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  bb->kill = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  bb->dom_in = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  bb->dom_out = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  bb->max_int_pressure = bb->max_fp_pressure = 0;
  if (insn != NULL) {
    if (optimize_level == 0)
      setup_insn_data (gen_ctx, insn, bb);
    else
      add_new_bb_insn (gen_ctx, insn, bb, TRUE);
  }
  return bb;
}

static void add_new_bb (gen_ctx_t gen_ctx, bb_t bb) {
  DLIST_APPEND (bb_t, curr_cfg->bbs, bb);
  bb->index = curr_bb_index++;
}

static void insert_new_bb_after (gen_ctx_t gen_ctx, bb_t after, bb_t bb) {
  DLIST_INSERT_AFTER (bb_t, curr_cfg->bbs, after, bb);
  bb->index = curr_bb_index++;
}

static void insert_new_bb_before (gen_ctx_t gen_ctx, bb_t before, bb_t bb) {
  DLIST_INSERT_BEFORE (bb_t, curr_cfg->bbs, before, bb);
  bb->index = curr_bb_index++;
}

static edge_t create_edge (gen_ctx_t gen_ctx, bb_t src, bb_t dst, int fall_through_p,
                           int append_p) {
  edge_t e = gen_malloc (gen_ctx, sizeof (struct edge));

  e->src = src;
  e->dst = dst;
  if (append_p) {
    DLIST_APPEND (in_edge_t, dst->in_edges, e);
    DLIST_APPEND (out_edge_t, src->out_edges, e);
  } else {
    DLIST_PREPEND (in_edge_t, dst->in_edges, e);
    DLIST_PREPEND (out_edge_t, src->out_edges, e);
  }
  e->fall_through_p = fall_through_p;
  e->back_edge_p = e->flag1 = e->flag2 = FALSE;
  return e;
}

static void delete_edge (gen_ctx_t gen_ctx, edge_t e) {
  DLIST_REMOVE (out_edge_t, e->src->out_edges, e);
  DLIST_REMOVE (in_edge_t, e->dst->in_edges, e);
  gen_free (gen_ctx, e);
}

static edge_t find_edge (bb_t src, bb_t dst) {
  for (edge_t e = DLIST_HEAD (out_edge_t, src->out_edges); e != NULL;
       e = DLIST_NEXT (out_edge_t, e))
    if (e->dst == dst) return e;
  return NULL;
}

static void delete_bb (gen_ctx_t gen_ctx, bb_t bb) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  edge_t e, next_e;

  for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = next_e) {
    next_e = DLIST_NEXT (out_edge_t, e);
    delete_edge (gen_ctx, e);
  }
  for (e = DLIST_HEAD (in_edge_t, bb->in_edges); e != NULL; e = next_e) {
    next_e = DLIST_NEXT (in_edge_t, e);
    delete_edge (gen_ctx, e);
  }
  if (bb->loop_node != NULL) {
    if (bb->loop_node->parent->entry == bb->loop_node) bb->loop_node->parent->entry = NULL;
    DLIST_REMOVE (loop_node_t, bb->loop_node->parent->children, bb->loop_node);
    if (bb->loop_node->u.preheader_loop != NULL)
      bb->loop_node->u.preheader_loop->u.preheader = NULL;
    gen_free (gen_ctx, bb->loop_node);
  }
  DLIST_REMOVE (bb_t, curr_cfg->bbs, bb);
  bitmap_destroy (bb->in);
  bitmap_destroy (bb->out);
  bitmap_destroy (bb->gen);
  bitmap_destroy (bb->kill);
  bitmap_destroy (bb->dom_in);
  bitmap_destroy (bb->dom_out);
  gen_free (gen_ctx, bb);
}

static void print_bb_insn (gen_ctx_t gen_ctx, bb_insn_t bb_insn, int with_notes_p);

/* Return BB to put insns from edge E.  If necessary, split edge by creating new bb, bb enumeration
   and new bb bitmaps can be invalid after that.  Loop info is undefined for the new bb. */
static bb_t split_edge_if_necessary (gen_ctx_t gen_ctx, edge_t e) {
  MIR_context_t ctx = gen_ctx->ctx;
  size_t i;
  bb_t new_bb, src = e->src, dst = e->dst;
  edge_t e2;
  bb_insn_t last_bb_insn = DLIST_TAIL (bb_insn_t, src->bb_insns);
  bb_insn_t first_bb_insn = DLIST_HEAD (bb_insn_t, dst->bb_insns);
  MIR_insn_t insn, tail_insn, last_insn = last_bb_insn->insn, first_insn = first_bb_insn->insn;
  DEBUG (4, {
    fprintf (debug_file, "    Splitting bb%lu->bb%lu:\n", (unsigned long) src->index,
             (unsigned long) dst->index);
  });
  if (DLIST_HEAD (out_edge_t, src->out_edges) == DLIST_TAIL (out_edge_t, src->out_edges)
      || e->fall_through_p) { /* fall through or src with one dest */
    if (e->fall_through_p) {
      insn = MIR_new_insn_arr (ctx, MIR_USE, 0, NULL); /* just nop */
      MIR_insert_insn_after (ctx, curr_func_item, last_insn, insn);
    } else if (DLIST_HEAD (in_edge_t, src->in_edges) == DLIST_TAIL (in_edge_t, src->in_edges)) {
      return src;
    } else { /* jump with one dest only: move jmp to new fall-though block */
      gen_assert (last_insn->code == MIR_JMP || last_insn->code == MIR_RET
                  || last_insn->code == MIR_JRET);
      delete_bb_insn (gen_ctx, last_bb_insn);
      insn = last_insn;
    }
    new_bb = create_bb (gen_ctx, insn);
    insert_new_bb_after (gen_ctx, src, new_bb);
    DLIST_REMOVE (in_edge_t, dst->in_edges, e);
    e->dst = new_bb;
    DLIST_APPEND (in_edge_t, new_bb->in_edges, e);
    create_edge (gen_ctx, new_bb, dst, e->fall_through_p, TRUE);
    e->fall_through_p = TRUE;
    DEBUG (4, {
      fprintf (debug_file, "     creating fall through bb%lu after bb%lu, redirect the edge to it",
               (unsigned long) new_bb->index, (unsigned long) src->index);
      fprintf (debug_file, ", and create edge bb%lu->bb%lu:\n", (unsigned long) new_bb->index,
               (unsigned long) dst->index);
      fprintf (debug_file, "       new bb insn is ");
      print_bb_insn (gen_ctx, (bb_insn_t) insn->data, FALSE);
    });
  } else if (DLIST_HEAD (in_edge_t, dst->in_edges) == DLIST_TAIL (in_edge_t, dst->in_edges)) {
    gen_assert (first_insn->code == MIR_LABEL);
    if (first_bb_insn == DLIST_TAIL (bb_insn_t, dst->bb_insns)) return dst;
    /* non-fall through dest with one source only: move dest label to new block */
    delete_bb_insn (gen_ctx, first_bb_insn);
    new_bb = create_bb (gen_ctx, first_insn);
    insert_new_bb_before (gen_ctx, dst, new_bb);
    DLIST_REMOVE (in_edge_t, dst->in_edges, e);
    e->dst = new_bb;
    DLIST_APPEND (in_edge_t, new_bb->in_edges, e);
    create_edge (gen_ctx, new_bb, dst, TRUE, TRUE);
    DEBUG (4, {
      fprintf (debug_file, "     creating bb%lu before bb%lu, redirect the edge to it",
               (unsigned long) new_bb->index, (unsigned long) dst->index);
      fprintf (debug_file, ", and create fall-through edge bb%lu->bb%lu:\n",
               (unsigned long) new_bb->index, (unsigned long) dst->index);
      fprintf (debug_file, "       new bb insn is ");
      print_bb_insn (gen_ctx, (bb_insn_t) first_insn->data, FALSE);
    });
  } else { /* critical non-fall through edge: */
    gen_assert (first_insn->code == MIR_LABEL);
    for (e2 = DLIST_HEAD (in_edge_t, dst->in_edges); e2 != NULL; e2 = DLIST_NEXT (in_edge_t, e2)) {
      if (e2->fall_through_p) break;
      gen_assert (DLIST_TAIL (bb_insn_t, e2->src->bb_insns) != NULL
                  && MIR_any_branch_code_p (DLIST_TAIL (bb_insn_t, e2->src->bb_insns)->insn->code));
    }
    if (e2 != NULL) { /* make fall through edge to dst a jump edge */
      gen_assert (e2->dst == dst);
      insn = MIR_new_insn (ctx, MIR_JMP, MIR_new_label_op (ctx, first_insn));
      tail_insn = DLIST_TAIL (bb_insn_t, e2->src->bb_insns)->insn;
      if (DLIST_NEXT (out_edge_t, e2) == NULL && DLIST_PREV (out_edge_t, e2) == NULL) {
        /* e2->src with the only output edge: just put jump at the end of e2->src */
        gen_assert (!MIR_any_branch_code_p (tail_insn->code));
        gen_add_insn_after (gen_ctx, tail_insn, insn);
        e2->fall_through_p = FALSE;
        DEBUG (4, {
          fprintf (debug_file,
                   "     Make edge bb%lu->bb%lu a non-fall through, add new insn at the of bb%lu ",
                   (unsigned long) e2->src->index, (unsigned long) e2->dst->index,
                   (unsigned long) e2->src->index);
          print_bb_insn (gen_ctx, (bb_insn_t) insn->data, FALSE);
        });
      } else {
        MIR_insert_insn_after (ctx, curr_func_item, tail_insn, insn);
        new_bb = create_bb (gen_ctx, insn);
        insert_new_bb_after (gen_ctx, e2->src, new_bb);
        DLIST_REMOVE (in_edge_t, e2->dst->in_edges, e2);
        e2->dst = new_bb;
        DLIST_APPEND (in_edge_t, new_bb->in_edges, e2);
        create_edge (gen_ctx, new_bb, dst, FALSE, TRUE);
        DEBUG (4, {
          fprintf (debug_file,
                   "     creating bb%lu after bb%lu, redirect edge bb%lu->bb%lu to bb%lu",
                   (unsigned long) new_bb->index, (unsigned long) e2->src->index,
                   (unsigned long) e2->src->index, (unsigned long) dst->index,
                   (unsigned long) new_bb->index);
          fprintf (debug_file, ", and create jump edge bb%lu->bb%lu:\n",
                   (unsigned long) new_bb->index, (unsigned long) dst->index);
          fprintf (debug_file, "       new bb insn is ");
          print_bb_insn (gen_ctx, (bb_insn_t) insn->data, FALSE);
        });
      }
    }
    /* add fall through new block before dst */
    insn = MIR_new_label (ctx);
    MIR_insert_insn_before (ctx, curr_func_item, first_insn, insn);
    new_bb = create_bb (gen_ctx, insn);
    insert_new_bb_before (gen_ctx, dst, new_bb);
    DLIST_REMOVE (in_edge_t, dst->in_edges, e);
    e->dst = new_bb;
    DLIST_APPEND (in_edge_t, new_bb->in_edges, e);
    create_edge (gen_ctx, new_bb, dst, TRUE, TRUE);
    DEBUG (4, {
      fprintf (debug_file, "     creating bb%lu before bb%lu, redirect the edge to it",
               (unsigned long) new_bb->index, (unsigned long) dst->index);
      fprintf (debug_file, ", and create fall-through edge bb%lu->bb%lu:\n",
               (unsigned long) new_bb->index, (unsigned long) dst->index);
      fprintf (debug_file, "       new bb insn is ");
      print_bb_insn (gen_ctx, (bb_insn_t) insn->data, FALSE);
      fprintf (debug_file, "       change src bb insn ");
      print_bb_insn (gen_ctx, last_bb_insn, FALSE);
    });
    /* change label first_insn to label insn in src */
    if (last_insn->code != MIR_SWITCH) {
      gen_assert (last_insn->ops[0].mode == MIR_OP_LABEL
                  && last_insn->ops[0].u.label == first_insn);
      last_insn->ops[0] = MIR_new_label_op (ctx, insn);
    } else {
      for (i = 1; i < last_insn->nops; i++)
        if (last_insn->ops[i].u.label == first_insn) break;
      gen_assert (i < last_insn->nops);
      last_insn->ops[i] = MIR_new_label_op (ctx, insn);
    }
    DEBUG (4, {
      fprintf (debug_file, "         to insn ");
      print_bb_insn (gen_ctx, last_bb_insn, FALSE);
    });
  }
  return new_bb;
}

static void DFS (bb_t bb, size_t *pre, size_t *rpost) {
  edge_t e;

  bb->pre = (*pre)++;
  for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e))
    if (e->dst->pre == 0)
      DFS (e->dst, pre, rpost);
    else if (e->dst->rpost == 0)
      e->back_edge_p = TRUE;
  bb->rpost = (*rpost)--;
}

static void enumerate_bbs (gen_ctx_t gen_ctx) {
  size_t pre, rpost;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    bb->pre = bb->rpost = 0;
  pre = 1;
  rpost = DLIST_LENGTH (bb_t, curr_cfg->bbs);
  DFS (DLIST_HEAD (bb_t, curr_cfg->bbs), &pre, &rpost);
}

static loop_node_t top_loop_node (bb_t bb) {
  for (loop_node_t loop_node = bb->loop_node;; loop_node = loop_node->parent)
    if (loop_node->parent == NULL) return loop_node;
}

static loop_node_t create_loop_node (gen_ctx_t gen_ctx, bb_t bb) {
  loop_node_t loop_node = gen_malloc (gen_ctx, sizeof (struct loop_node));

  loop_node->index = curr_loop_node_index++;
  loop_node->bb = bb;
  if (bb != NULL) bb->loop_node = loop_node;
  loop_node->parent = NULL;
  loop_node->entry = NULL;
  loop_node->u.preheader = NULL;
  loop_node->max_int_pressure = loop_node->max_fp_pressure = 0;
  DLIST_INIT (loop_node_t, loop_node->children);
  return loop_node;
}

static int process_loop (gen_ctx_t gen_ctx, bb_t entry_bb) {
  edge_t e;
  loop_node_t loop_node, new_loop_node, queue_node;
  bb_t queue_bb;

  VARR_TRUNC (loop_node_t, loop_nodes, 0);
  VARR_TRUNC (loop_node_t, queue_nodes, 0);
  bitmap_clear (temp_bitmap);
  for (e = DLIST_HEAD (in_edge_t, entry_bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e))
    if (e->back_edge_p && e->src != entry_bb) {
      loop_node = top_loop_node (e->src);
      if (!bitmap_set_bit_p (temp_bitmap, loop_node->index)
          || (e->src->pre == 0 && e->src->rpost == 0))
        continue; /* processed or unreachable */
      VARR_PUSH (loop_node_t, loop_nodes, loop_node);
      VARR_PUSH (loop_node_t, queue_nodes, loop_node);
    }
  while (VARR_LENGTH (loop_node_t, queue_nodes) != 0) {
    queue_node = VARR_POP (loop_node_t, queue_nodes);
    if ((queue_bb = queue_node->bb) == NULL) queue_bb = queue_node->entry->bb; /* subloop */
    /* entry block is achieved which means multiple entry loop -- just ignore */
    if (queue_bb == DLIST_HEAD (bb_t, curr_cfg->bbs)) return FALSE;
    for (e = DLIST_HEAD (in_edge_t, queue_bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e))
      if (e->src != entry_bb) {
        loop_node = top_loop_node (e->src);
        if (!bitmap_set_bit_p (temp_bitmap, loop_node->index)
            || (e->src->pre == 0 && e->src->rpost == 0))
          continue; /* processed or unreachable */
        VARR_PUSH (loop_node_t, loop_nodes, loop_node);
        VARR_PUSH (loop_node_t, queue_nodes, loop_node);
      }
  }
  loop_node = entry_bb->loop_node;
  VARR_PUSH (loop_node_t, loop_nodes, loop_node);
  new_loop_node = create_loop_node (gen_ctx, NULL);
  new_loop_node->entry = loop_node;
  while (VARR_LENGTH (loop_node_t, loop_nodes) != 0) {
    loop_node = VARR_POP (loop_node_t, loop_nodes);
    DLIST_APPEND (loop_node_t, new_loop_node->children, loop_node);
    loop_node->parent = new_loop_node;
  }
  return TRUE;
}

static void setup_loop_pressure (gen_ctx_t gen_ctx, loop_node_t loop_node) {
  for (loop_node_t curr = DLIST_HEAD (loop_node_t, loop_node->children); curr != NULL;
       curr = DLIST_NEXT (loop_node_t, curr)) {
    if (curr->bb == NULL) {
      setup_loop_pressure (gen_ctx, curr);
    } else {
      curr->max_int_pressure = curr->bb->max_int_pressure;
      curr->max_fp_pressure = curr->bb->max_fp_pressure;
    }
    if (loop_node->max_int_pressure < curr->max_int_pressure)
      loop_node->max_int_pressure = curr->max_int_pressure;
    if (loop_node->max_fp_pressure < curr->max_fp_pressure)
      loop_node->max_fp_pressure = curr->max_fp_pressure;
  }
}

static int compare_bb_loop_nodes (const void *p1, const void *p2) {
  bb_t bb1 = (*(const loop_node_t *) p1)->bb, bb2 = (*(const loop_node_t *) p2)->bb;

  return bb1->rpost > bb2->rpost ? -1 : bb1->rpost < bb2->rpost ? 1 : 0;
}

static int build_loop_tree (gen_ctx_t gen_ctx) {
  loop_node_t loop_node;
  edge_t e;
  int loops_p = FALSE;

  curr_loop_node_index = 0;
  enumerate_bbs (gen_ctx);
  VARR_TRUNC (loop_node_t, loop_entries, 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    loop_node = create_loop_node (gen_ctx, bb);
    loop_node->entry = loop_node;
    for (e = DLIST_HEAD (in_edge_t, bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e))
      if (e->back_edge_p) {
        VARR_PUSH (loop_node_t, loop_entries, loop_node);
        break;
      }
  }
  qsort (VARR_ADDR (loop_node_t, loop_entries), VARR_LENGTH (loop_node_t, loop_entries),
         sizeof (loop_node_t), compare_bb_loop_nodes);
  for (size_t i = 0; i < VARR_LENGTH (loop_node_t, loop_entries); i++)
    if (process_loop (gen_ctx, VARR_GET (loop_node_t, loop_entries, i)->bb)) loops_p = TRUE;
  curr_cfg->root_loop_node = create_loop_node (gen_ctx, NULL);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    if ((loop_node = top_loop_node (bb)) != curr_cfg->root_loop_node) {
      DLIST_APPEND (loop_node_t, curr_cfg->root_loop_node->children, loop_node);
      loop_node->parent = curr_cfg->root_loop_node;
    }
  setup_loop_pressure (gen_ctx, curr_cfg->root_loop_node);
  return loops_p;
}

static void destroy_loop_tree (gen_ctx_t gen_ctx, loop_node_t root) {
  loop_node_t node, next;

  if (root->bb != NULL) {
    root->u.preheader_loop = NULL;
    root->bb->loop_node = NULL;
  } else {
    for (node = DLIST_HEAD (loop_node_t, root->children); node != NULL; node = next) {
      next = DLIST_NEXT (loop_node_t, node);
      destroy_loop_tree (gen_ctx, node);
    }
  }
  gen_free (gen_ctx, root);
}

static void update_max_var (gen_ctx_t gen_ctx, MIR_reg_t reg) {
  if (reg == MIR_NON_VAR) return;
  if (curr_cfg->max_var < reg) curr_cfg->max_var = reg;
}

static MIR_reg_t gen_new_temp_reg (gen_ctx_t gen_ctx, MIR_type_t type, MIR_func_t func) {
  MIR_reg_t reg = _MIR_new_temp_reg (gen_ctx->ctx, type, func) + MAX_HARD_REG;

  update_max_var (gen_ctx, reg);
  return reg;
}

static MIR_reg_t get_max_var (gen_ctx_t gen_ctx) { return curr_cfg->max_var; }

static int move_code_p (MIR_insn_code_t code) {
  return code == MIR_MOV || code == MIR_FMOV || code == MIR_DMOV || code == MIR_LDMOV;
}

static int move_p (MIR_insn_t insn) {
  return (move_code_p (insn->code) && insn->ops[0].mode == MIR_OP_VAR
          && insn->ops[1].mode == MIR_OP_VAR && insn->ops[0].u.var > MAX_HARD_REG
          && insn->ops[1].u.var > MAX_HARD_REG);
}

static int imm_move_p (MIR_insn_t insn) {
  return (move_code_p (insn->code) && insn->ops[0].mode == MIR_OP_VAR
          && insn->ops[0].u.var > MAX_HARD_REG
          && (insn->ops[1].mode == MIR_OP_INT || insn->ops[1].mode == MIR_OP_UINT
              || insn->ops[1].mode == MIR_OP_FLOAT || insn->ops[1].mode == MIR_OP_DOUBLE
              || insn->ops[1].mode == MIR_OP_LDOUBLE || insn->ops[1].mode == MIR_OP_REF));
}

typedef struct {
  MIR_insn_t insn;
  size_t nops, op_num, op_part_num;
} insn_var_iterator_t;

static inline void insn_var_iterator_init (insn_var_iterator_t *iter, MIR_insn_t insn) {
  iter->insn = insn;
  iter->nops = insn->nops;
  iter->op_num = 0;
  iter->op_part_num = 0;
}

static inline int input_insn_var_iterator_next (gen_ctx_t gen_ctx, insn_var_iterator_t *iter,
                                                MIR_reg_t *var, int *op_num) {
  MIR_op_t *op_ref;
  int out_p;

  while (iter->op_num < iter->nops) {
    *op_num = (int) iter->op_num;
    MIR_insn_op_mode (gen_ctx->ctx, iter->insn, iter->op_num, &out_p);
    op_ref = &iter->insn->ops[iter->op_num];
    if (out_p && op_ref->mode != MIR_OP_VAR_MEM) {
      iter->op_num++;
      continue;
    }
    while (iter->op_part_num < 2) {
      if (op_ref->mode == MIR_OP_VAR_MEM) {
        *var = iter->op_part_num == 0 ? op_ref->u.var_mem.base : op_ref->u.var_mem.index;
        if (*var == MIR_NON_VAR) {
          iter->op_part_num++;
          continue;
        }
      } else if (iter->op_part_num > 0) {
        break;
      } else if (op_ref->mode == MIR_OP_VAR) {
        *var = op_ref->u.var;
      } else
        break;
      iter->op_part_num++;
      return TRUE;
    }
    iter->op_num++;
    iter->op_part_num = 0;
  }
  return FALSE;
}

static inline int output_insn_var_iterator_next (gen_ctx_t gen_ctx, insn_var_iterator_t *iter,
                                                 MIR_reg_t *var, int *op_num) {
  MIR_op_t *op_ref;
  int out_p;

  while (iter->op_num < iter->nops) {
    *op_num = (int) iter->op_num;
    MIR_insn_op_mode (gen_ctx->ctx, iter->insn, iter->op_num, &out_p);
    op_ref = &iter->insn->ops[iter->op_num];
    if (!out_p || op_ref->mode == MIR_OP_VAR_MEM) {
      iter->op_num++;
      continue;
    }
    gen_assert (op_ref->mode == MIR_OP_VAR);
    *var = op_ref->u.var;
    iter->op_num++;
    return TRUE;
  }
  return FALSE;
}

#define FOREACH_IN_INSN_VAR(gen_ctx, iterator, insn, var, op_num) \
  for (insn_var_iterator_init (&iterator, insn);                  \
       input_insn_var_iterator_next (gen_ctx, &iterator, &var, &op_num);)

#define FOREACH_OUT_INSN_VAR(gen_ctx, iterator, insn, var, op_num) \
  for (insn_var_iterator_init (&iterator, insn);                   \
       output_insn_var_iterator_next (gen_ctx, &iterator, &var, &op_num);)

#if !MIR_NO_GEN_DEBUG
static void output_in_edges (gen_ctx_t gen_ctx, bb_t bb) {
  edge_t e;

  fprintf (debug_file, "  in edges:");
  for (e = DLIST_HEAD (in_edge_t, bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e)) {
    fprintf (debug_file, " %3lu%s%s", (unsigned long) e->src->index, e->fall_through_p ? "f" : "",
             e->back_edge_p ? "*" : "");
  }
  fprintf (debug_file, "\n");
}

static void output_out_edges (gen_ctx_t gen_ctx, bb_t bb) {
  edge_t e;

  fprintf (debug_file, "  out edges:");
  for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e)) {
    fprintf (debug_file, " %3lu%s%s", (unsigned long) e->dst->index, e->fall_through_p ? "f" : "",
             e->back_edge_p ? "*" : "");
  }
  fprintf (debug_file, "\n");
}

/* When print_name_p, treat as reg bitmap. */
static void output_bitmap (gen_ctx_t gen_ctx, const char *head, bitmap_t bm, int print_name_p,
                           MIR_reg_t *reg_map) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t reg;
  size_t nel;
  bitmap_iterator_t bi;

  if (bm == NULL || bitmap_empty_p (bm)) return;
  fprintf (debug_file, "%s", head);
  FOREACH_BITMAP_BIT (bi, bm, nel) {
    fprintf (debug_file, " %3lu", (unsigned long) nel);
    if (print_name_p && (reg_map != NULL || nel > MAX_HARD_REG)) {
      reg = (MIR_reg_t) nel;
      if (reg_map != NULL) reg = reg_map[nel];
      gen_assert (reg >= MAX_HARD_REG);
      fprintf (debug_file, "(%s:%s)",
               MIR_type_str (ctx, MIR_reg_type (ctx, reg - MAX_HARD_REG, curr_func_item->u.func)),
               MIR_reg_name (ctx, reg - MAX_HARD_REG, curr_func_item->u.func));
    }
  }
  fprintf (debug_file, "\n");
}

static void print_insn (gen_ctx_t gen_ctx, MIR_insn_t insn, int newln_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  int flag;
  MIR_op_t op;

  MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, FALSE);
  for (size_t i = 0; i < insn->nops; i++) {
    op = insn->ops[i];
    if (op.mode == MIR_OP_VAR_MEM && op.u.var_mem.nloc != 0) {
      flag = VARR_GET (mem_attr_t, mem_attrs, op.u.var_mem.nloc).alloca_flag;
      fprintf (debug_file, " # m%lu%s", (unsigned long) op.u.var_mem.nloc,
               !flag                               ? ""
               : flag & (MAY_ALLOCA | MUST_ALLOCA) ? "au"
               : flag & MAY_ALLOCA                 ? "a"
                                                   : "u");
    }
  }
  if (newln_p) fprintf (debug_file, "\n");
}

static void print_op_data (gen_ctx_t gen_ctx, void *op_data, bb_insn_t from);
static void print_bb_insn (gen_ctx_t gen_ctx, bb_insn_t bb_insn, int with_notes_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_op_t op;
  int first_p;
  size_t nel;
  bitmap_iterator_t bi;

  print_insn (gen_ctx, bb_insn->insn, FALSE);
  fprintf (debug_file, " # indexes: ");
  for (size_t i = 0; i < bb_insn->insn->nops; i++) {
    if (i != 0) fprintf (debug_file, ",");
    print_op_data (gen_ctx, bb_insn->insn->ops[i].data, bb_insn);
  }
  if (with_notes_p) {
    for (dead_var_t dv = DLIST_HEAD (dead_var_t, bb_insn->insn_dead_vars); dv != NULL;
         dv = DLIST_NEXT (dead_var_t, dv)) {
      op.mode = MIR_OP_VAR;
      op.u.var = dv->var;
      fprintf (debug_file,
               dv == DLIST_HEAD (dead_var_t, bb_insn->insn_dead_vars) ? " # dead: " : " ");
      MIR_output_op (ctx, debug_file, op, curr_func_item->u.func);
    }
    if (MIR_call_code_p (bb_insn->insn->code)) {
      first_p = TRUE;
      FOREACH_BITMAP_BIT (bi, bb_insn->call_hard_reg_args, nel) {
        fprintf (debug_file, first_p ? " # call used: hr%ld" : " hr%ld", (unsigned long) nel);
        first_p = FALSE;
      }
    }
  }
  fprintf (debug_file, "\n");
}

static void print_CFG (gen_ctx_t gen_ctx, int bb_p, int pressure_p, int insns_p, int insn_index_p,
                       void (*bb_info_print_func) (gen_ctx_t, bb_t)) {
  bb_t bb, insn_bb;

  if (optimize_level == 0) {
    bb = NULL;
    for (MIR_insn_t insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
         insn = DLIST_NEXT (MIR_insn_t, insn)) {
      if (bb_p && (insn_bb = get_insn_data_bb (insn)) != bb) {
        bb = insn_bb;
        fprintf (debug_file, "BB %3lu:\n", (unsigned long) bb->index);
        output_in_edges (gen_ctx, bb);
        output_out_edges (gen_ctx, bb);
        if (bb_info_print_func != NULL) {
          bb_info_print_func (gen_ctx, bb);
          fprintf (debug_file, "\n");
        }
      }
      if (insns_p) MIR_output_insn (gen_ctx->ctx, debug_file, insn, curr_func_item->u.func, TRUE);
    }
    return;
  }
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    if (bb_p) {
      fprintf (debug_file, "BB %3lu", (unsigned long) bb->index);
      if (pressure_p)
        fprintf (debug_file, " (pressure: int=%d, fp=%d)", bb->max_int_pressure,
                 bb->max_fp_pressure);
      if (bb->loop_node == NULL)
        fprintf (debug_file, "\n");
      else
        fprintf (debug_file, " (loop%3lu):\n", (unsigned long) bb->loop_node->parent->index);
      output_in_edges (gen_ctx, bb);
      output_out_edges (gen_ctx, bb);
      if (bb_info_print_func != NULL) {
        bb_info_print_func (gen_ctx, bb);
        fprintf (debug_file, "\n");
      }
    }
    if (insns_p) {
      for (bb_insn_t bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
           bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
        if (insn_index_p) fprintf (debug_file, "  %-5lu", (unsigned long) bb_insn->index);
        print_bb_insn (gen_ctx, bb_insn, TRUE);
      }
      fprintf (debug_file, "\n");
    }
  }
}

static void print_varr_insns (gen_ctx_t gen_ctx, const char *title, VARR (bb_insn_t) * bb_insns) {
  fprintf (debug_file, "%s insns:\n", title);
  for (size_t i = 0; i < VARR_LENGTH (bb_insn_t, bb_insns); i++) {
    bb_insn_t bb_insn = VARR_GET (bb_insn_t, bb_insns, i);
    if (bb_insn == NULL) continue;
    fprintf (debug_file, "  %-5lu", (unsigned long) bb_insn->index);
    print_bb_insn (gen_ctx, bb_insn, TRUE);
  }
}

static void print_loop_subtree (gen_ctx_t gen_ctx, loop_node_t root, int level, int bb_p) {
  if (root->bb != NULL && !bb_p) return;
  for (int i = 0; i < 2 * level + 2; i++) fprintf (debug_file, " ");
  if (root->bb != NULL) {
    gen_assert (DLIST_HEAD (loop_node_t, root->children) == NULL);
    fprintf (debug_file, "BB%-3lu (pressure: int=%d, fp=%d)", (unsigned long) root->bb->index,
             root->max_int_pressure, root->max_fp_pressure);
    if (root->bb != NULL && root->u.preheader_loop != NULL)
      fprintf (debug_file, " (loop of the preheader - loop%lu)",
               (unsigned long) root->u.preheader_loop->index);
    fprintf (debug_file, "\n");
    return;
  }
  fprintf (debug_file, "Loop%3lu (pressure: int=%d, fp=%d)", (unsigned long) root->index,
           root->max_int_pressure, root->max_fp_pressure);
  if (curr_cfg->root_loop_node == root || root->entry == NULL)
    fprintf (debug_file, ":\n");
  else {
    if (root->bb == NULL && root->u.preheader != NULL)
      fprintf (debug_file, " (preheader - bb%lu)", (unsigned long) root->u.preheader->bb->index);
    fprintf (debug_file, " (entry - bb%lu):\n", (unsigned long) root->entry->bb->index);
  }
  for (loop_node_t node = DLIST_HEAD (loop_node_t, root->children); node != NULL;
       node = DLIST_NEXT (loop_node_t, node))
    print_loop_subtree (gen_ctx, node, level + 1, bb_p);
}

static void print_loop_tree (gen_ctx_t gen_ctx, int bb_p) {
  if (curr_cfg->root_loop_node == NULL) return;
  fprintf (debug_file, "Loop Tree\n");
  print_loop_subtree (gen_ctx, curr_cfg->root_loop_node, 0, bb_p);
}

#endif

static void rename_op_reg (gen_ctx_t gen_ctx, MIR_op_t *op_ref, MIR_reg_t reg, MIR_reg_t new_reg,
                           MIR_insn_t insn, int print_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  int change_p = FALSE;

  gen_assert (reg > MAX_HARD_REG);
  if (op_ref->mode == MIR_OP_VAR && op_ref->u.var == reg) {
    op_ref->u.var = new_reg;
    change_p = TRUE;
  } else if (op_ref->mode == MIR_OP_VAR_MEM) {
    if (op_ref->u.var_mem.base == reg) {
      op_ref->u.var_mem.base = new_reg;
      change_p = TRUE;
    }
    if (op_ref->u.var_mem.index == reg) {
      op_ref->u.var_mem.index = new_reg;
      change_p = TRUE;
    }
  }
  if (!change_p || !print_p) return; /* definition was already changed from another use */
  DEBUG (2, {
    MIR_func_t func = curr_func_item->u.func;

    fprintf (debug_file, "    Change %s to %s in insn %-5lu",
             MIR_reg_name (ctx, reg - MAX_HARD_REG, func),
             MIR_reg_name (ctx, new_reg - MAX_HARD_REG, func),
             (long unsigned) ((bb_insn_t) insn->data)->index);
    print_bb_insn (gen_ctx, insn->data, FALSE);
  });
}

/* O(1) equivalent of `MIR_reg_hard_reg_name (ctx, var - MAX_HARD_REG, func) != NULL`
   for an operand var.  MIR_reg_hard_reg_name goes through find_rd_by_reg, which
   pushes a temp descriptor, hashes, does an HTAB_FIND and pops -- far too costly
   for the per-instruction GVN predicates below, where it dominated codegen of
   large functions.  tied_regs holds exactly "reg is tied to a hard reg": it is
   filled in build_func_cfg and kept current through SSA renaming (get_new_reg).
   A var that *is* a hard reg counts as tied, which is the conservative answer
   for every caller here (it only ever suppresses a transformation). */
static inline int gen_tied_var_p (gen_ctx_t gen_ctx, MIR_reg_t var) {
  return var <= MAX_HARD_REG || bitmap_bit_p (tied_regs, var);
}

static void update_tied_regs (gen_ctx_t gen_ctx, MIR_reg_t reg) {
  gen_assert (reg > MAX_HARD_REG);
  if (reg == MIR_NON_VAR
      || MIR_reg_hard_reg_name (gen_ctx->ctx, reg - MAX_HARD_REG, curr_func_item->u.func) == NULL)
    return;
  bitmap_set_bit_p (tied_regs, reg);
}

static long remove_unreachable_bbs (gen_ctx_t gen_ctx);

/* Triage aid: MIR_GEN_SKIP=gvn,licm,... skips the named optimizing passes
   (clone_bbs gvn copy_prop dse licm pressure_relief ssa_combine jump_opt
   coalesce combine), to find the one behind a miscompile;
   MIR_GEN_SKIP_EXCEPT=name still runs them on that one function, to find
   the function. */
static int gen_skip_p_1 (gen_ctx_t gen_ctx, const char *pass) {
  static const char *skip, *except;
  static int init_p;
  size_t n = strlen (pass);
  if (!init_p) {
    skip = getenv ("MIR_GEN_SKIP");
    except = getenv ("MIR_GEN_SKIP_EXCEPT");
    init_p = 1;
  }
  if (skip == NULL) return 0;
  if (except != NULL && strcmp (except, curr_func_item->u.func->name) == 0) return 0;
  for (const char *p = skip; (p = strstr (p, pass)) != NULL; p += n)
    if ((p == skip || p[-1] == ',') && (p[n] == '\0' || p[n] == ',')) return 1;
  return 0;
}

static void MIR_UNUSED new_temp_op (gen_ctx_t gen_ctx, MIR_op_t *temp_op) {
  MIR_context_t ctx = gen_ctx->ctx;
  *temp_op = MIR_new_reg_op (ctx, _MIR_new_temp_reg (ctx, MIR_T_I64, curr_func_item->u.func));
}

static MIR_insn_t MIR_UNUSED find_bo (gen_ctx_t gen_ctx MIR_UNUSED, MIR_insn_t insn) {
  for (; insn != NULL; insn = DLIST_NEXT (MIR_insn_t, insn))
    if (insn->code == MIR_BO || insn->code == MIR_BNO || insn->code == MIR_UBO
        || insn->code == MIR_UBNO)
      return insn;
  gen_assert (FALSE);
  return NULL;
}

static int label_cmp (const void *l1, const void *l2) {
  const MIR_insn_t lab1 = *(const MIR_insn_t *) l1, lab2 = *(const MIR_insn_t *) l2;
  gen_assert (lab1->code == MIR_LABEL && lab2->code == MIR_LABEL);
  return lab1 < lab2 ? -1 : lab1 == lab2 ? 0 : 1;
}

static int noreturn_trap_call_p (MIR_insn_t insn) {
  MIR_item_t ref;
  if (insn->code != MIR_CALL || insn->nops < 2 || insn->ops[1].mode != MIR_OP_REF) return FALSE;
  ref = insn->ops[1].u.ref;
  return ref != NULL && ref->item_type == MIR_import_item && ref->u.import_id != NULL
         && strcmp (ref->u.import_id, "_safety_trap") == 0;
}

static void build_func_cfg (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t insn, insn2, next_insn, ret_insn, use_insn;
  MIR_insn_t new_insn MIR_UNUSED, new_label MIR_UNUSED, bo_insn MIR_UNUSED;
  size_t i, j, nops;
  MIR_op_t *op, temp_op1 MIR_UNUSED, temp_op2 MIR_UNUSED, temp_op3 MIR_UNUSED;
  MIR_reg_t reg;
  MIR_var_t mir_var;
  bb_t bb, bb2, prev_bb, entry_bb, exit_bb, label_bb;

  DLIST_INIT (bb_t, curr_cfg->bbs);
  curr_cfg->curr_bb_insn_index = 0;
  curr_cfg->max_var = MAX_HARD_REG;
  curr_cfg->root_loop_node = NULL;
  curr_bb_index = 0;
  jmpi_p = FALSE;
  for (i = 0; i < VARR_LENGTH (MIR_var_t, func->vars); i++) {
    mir_var = VARR_GET (MIR_var_t, func->vars, i);
    update_max_var (gen_ctx, MIR_reg (ctx, mir_var.name, func) + MAX_HARD_REG);
  }
  entry_bb = create_bb (gen_ctx, NULL);
  add_new_bb (gen_ctx, entry_bb);
  exit_bb = create_bb (gen_ctx, NULL);
  add_new_bb (gen_ctx, exit_bb);
  /* To deal with special cases like adding insns before call in
     machinize or moving invariant out of loop: */
  MIR_prepend_insn (ctx, curr_func_item, MIR_new_label (ctx));
  bb = create_bb (gen_ctx, NULL);
  add_new_bb (gen_ctx, bb);
  bitmap_clear (tied_regs);
  bitmap_clear (addr_regs);
  addr_insn_p = FALSE;
  jmpi_p = FALSE;
  VARR_TRUNC (MIR_insn_t, temp_insns, 0);
  VARR_TRUNC (MIR_insn_t, temp_insns2, 0);
  for (ret_insn = NULL, insn = DLIST_HEAD (MIR_insn_t, func->insns); insn != NULL;
       insn = next_insn) {
    next_insn = DLIST_NEXT (MIR_insn_t, insn);
    if (MIR_addr_code_p (insn->code)) {
      addr_insn_p = TRUE;
      bitmap_set_bit_p (addr_regs, insn->ops[1].u.reg + MAX_HARD_REG);
    } else if (insn->code == MIR_RET) {
      if (ret_insn != NULL) { /* we should have only one ret insn before generator */
        gen_assert (ret_insn == insn);
      } else if (func->global_vars != NULL) {
        VARR_TRUNC (MIR_op_t, temp_ops, 0);
        for (i = 0; i < VARR_LENGTH (MIR_var_t, func->global_vars); i++) {
          reg = MIR_reg (ctx, VARR_GET (MIR_var_t, func->global_vars, i).name, func) + MAX_HARD_REG;
          VARR_PUSH (MIR_op_t, temp_ops, _MIR_new_var_op (ctx, reg));
        }
        use_insn = MIR_new_insn_arr (ctx, MIR_USE, VARR_LENGTH (MIR_op_t, temp_ops),
                                     VARR_ADDR (MIR_op_t, temp_ops));
        MIR_insert_insn_before (ctx, curr_func_item, insn, use_insn);
        next_insn = use_insn;
        ret_insn = insn;
        continue;
      }
    } else if (MIR_call_code_p (insn->code) || MIR_atomic_code_p (insn->code)) {
      bb->call_p = TRUE;
    } else {
      switch (insn->code) { /* ??? should we copy result change before insn and bo */
#if defined(TARGET_EXPAND_ADDOS) || defined(TARGET_EXPAND_UADDOS)
      case MIR_ADDOS:
      case MIR_SUBOS: bo_insn = find_bo (gen_ctx, insn);
#ifndef TARGET_EXPAND_UADDOS
        if (bo_insn->code == MIR_UBO || bo_insn->code == MIR_UBNO) break;
#endif
#ifndef TARGET_EXPAND_ADDOS
        if (bo_insn->code == MIR_BO || bo_insn->code == MIR_BNO) break;
#endif
        insn->code = insn->code == MIR_ADDO ? MIR_ADDS : MIR_SUBS;
        new_temp_op (gen_ctx, &temp_op1);
        if (bo_insn->code == MIR_UBO || bo_insn->code == MIR_UBNO) {
          /* t1=a1;adds r,t1,a2; ublts r,t1,ov_label or t1=a1;subs r,t1,a2; ublts t1,res,ov_label */
          next_insn = new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op1, insn->ops[1]);
          MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
          insn->ops[1] = temp_op1;
          new_insn
            = MIR_new_insn (ctx, bo_insn->code == MIR_UBO ? MIR_UBLTS : MIR_UBGES, bo_insn->ops[0],
                            insn->code == MIR_ADDS ? insn->ops[0] : temp_op1,
                            insn->code == MIR_ADDS ? temp_op1 : insn->ops[0]);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        } else {
          /* ext32 t1,a1; ext32 t2,a2; (adds|subs) r,a1,a2; (add|sub) t1,t1,t2; ext32 t2,r;
             bne t1,t2,ov_lab */
          new_temp_op (gen_ctx, &temp_op2);
          next_insn = new_insn = MIR_new_insn (ctx, MIR_EXT32, temp_op1, insn->ops[1]);
          MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
          new_insn = MIR_new_insn (ctx, MIR_EXT32, temp_op2, insn->ops[2]);
          MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
          new_insn = MIR_new_insn (ctx, insn->code == MIR_ADDS ? MIR_ADD : MIR_SUB, temp_op1,
                                   temp_op1, temp_op2);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
          new_insn = MIR_new_insn (ctx, MIR_EXT32, temp_op2, insn->ops[0]);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
          new_insn = MIR_new_insn (ctx, bo_insn->code == MIR_BO ? MIR_BNE : MIR_BEQ,
                                   bo_insn->ops[0], temp_op1, temp_op2);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        }
        MIR_remove_insn (gen_ctx->ctx, curr_func_item, bo_insn);
        continue;
#endif
#if defined(TARGET_EXPAND_ADDO) || defined(TARGET_EXPAND_UADDO)
      case MIR_ADDO:
      case MIR_SUBO: bo_insn = find_bo (gen_ctx, insn);
#ifndef TARGET_EXPAND_UADDO
        if (bo_insn->code == MIR_UBO || bo_insn->code == MIR_UBNO) break;
#endif
#ifndef TARGET_EXPAND_ADDO
        if (bo_insn->code == MIR_BO || bo_insn->code == MIR_BNO) break;
#endif
        insn->code = insn->code == MIR_ADDO ? MIR_ADD : MIR_SUB;
        if (bo_insn->code == MIR_UBO || bo_insn->code == MIR_UBNO) {
          /* t1=a1;add r,t1,a2; ublt r,t1,ov_label or t1=a1;sub r,t1,a2; ublt t1,r,ov_lab */
          next_insn = new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op1, insn->ops[1]);
          MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
          insn->ops[1] = temp_op1;
          new_insn = MIR_new_insn (ctx, bo_insn->code == MIR_UBO ? MIR_UBLT : MIR_UBGE,
                                   bo_insn->ops[0], insn->code == MIR_ADD ? insn->ops[0] : temp_op1,
                                   insn->code == MIR_ADD ? temp_op1 : insn->ops[0]);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        } else {
          /* t1=a1;t2=a2;(add|sub) r,t1,t2;(lt t1,r,t1|lt t1,t1,r1);lt t2,t2,0;bne t2,t1,ov_lab */
          new_temp_op (gen_ctx, &temp_op1);
          new_temp_op (gen_ctx, &temp_op2);
          new_temp_op (gen_ctx, &temp_op3);
          next_insn = new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op1, insn->ops[1]);
          MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
          new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op2, insn->ops[2]);
          MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
          if (insn->code == MIR_ADDO)
            new_insn = MIR_new_insn (ctx, MIR_LT, temp_op1, insn->ops[0], temp_op1);
          else
            new_insn = MIR_new_insn (ctx, MIR_LT, temp_op1, temp_op1, insn->ops[0]);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
          new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op3, MIR_new_int_op (ctx, 0));
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
          new_insn = MIR_new_insn (ctx, MIR_LT, temp_op2, temp_op2, temp_op3);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
          new_insn = MIR_new_insn (ctx, bo_insn->code == MIR_BO ? MIR_BNE : MIR_BEQ,
                                   bo_insn->ops[0], temp_op1, temp_op2);
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        }
        MIR_remove_insn (gen_ctx->ctx, curr_func_item, bo_insn);
        continue;
#endif
#if defined(TARGET_EXPAND_MULOS) || defined(TARGET_EXPAND_UMULOS)
      case MIR_MULOS:
      case MIR_UMULOS:
        /* [u]ext32 t1,a1; [u]ext32 t2,a2;[u]mul t1,t1,t2; [u]ext32 r,t1;..; b(ne|eq) lab,t1,r */
        bo_insn = find_bo (gen_ctx, insn);
#ifndef TARGET_EXPAND_UMULOS
        if (bo_insn->code == MIR_UBO || bo_insn->code == MIR_UBNO) break;
#endif
#ifndef TARGET_EXPAND_MULOS
        if (bo_insn->code == MIR_BO || bo_insn->code == MIR_BNO) break;
#endif
        new_temp_op (gen_ctx, &temp_op1);
        new_temp_op (gen_ctx, &temp_op2);
        MIR_insn_code_t ext_code = insn->code == MIR_MULOS ? MIR_EXT32 : MIR_UEXT32;
        next_insn = new_insn = MIR_new_insn (ctx, ext_code, temp_op1, insn->ops[1]);
        MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
        new_insn = MIR_new_insn (ctx, ext_code, temp_op2, insn->ops[2]);
        MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
        new_insn = MIR_new_insn (ctx, ext_code, insn->ops[0], temp_op1);
        MIR_insert_insn_after (ctx, curr_func_item, insn, new_insn);
        insn->code = MIR_MUL;
        insn->ops[0] = temp_op1;
        insn->ops[1] = temp_op1;
        insn->ops[2] = temp_op2;
        new_insn
          = MIR_new_insn (ctx,
                          bo_insn->code == MIR_BO || bo_insn->code == MIR_UBO ? MIR_BNE : MIR_BEQ,
                          bo_insn->ops[0], new_insn->ops[0], new_insn->ops[1]);
        MIR_insert_insn_after (ctx, curr_func_item, bo_insn, new_insn);
        MIR_remove_insn (gen_ctx->ctx, curr_func_item, bo_insn);
        continue;
#endif
#if defined(TARGET_EXPAND_MULO) || defined(TARGET_EXPAND_UMULO)
      case MIR_MULO:
      case MIR_UMULO:
        /* t1=a1;t2=t2;mul r,t1,t2;...; [u]bno: bf lab,t1;[u]div t1,r,t1;bne lab,t,t2
           [u]bo: bf new_lab,t1;[u]div t1,r,t1;bne lab,t,t2;new_lab: */
        bo_insn = find_bo (gen_ctx, insn);
#ifndef TARGET_EXPAND_UMULO
        if (bo_insn->code == MIR_UBO || bo_insn->code == MIR_UBNO) break;
#endif
#ifndef TARGET_EXPAND_MULO
        if (bo_insn->code == MIR_BO || bo_insn->code == MIR_BNO) break;
#endif
        new_temp_op (gen_ctx, &temp_op1);
        new_temp_op (gen_ctx, &temp_op2);
        next_insn = new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op1, insn->ops[1]);
        MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
        new_insn = MIR_new_insn (ctx, MIR_MOV, temp_op2, insn->ops[2]);
        MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
        insn->code = MIR_MUL;
        insn->ops[1] = temp_op1;
        insn->ops[2] = temp_op2;
        if (bo_insn->code == MIR_BNO || bo_insn->code == MIR_UBNO) {
          new_insn = MIR_new_insn (ctx, MIR_BF, bo_insn->ops[0], temp_op1);
        } else {
          new_label = MIR_new_label (ctx);
          new_insn = MIR_new_insn (ctx, MIR_BF, MIR_new_label_op (ctx, new_label), temp_op1);
        }
        MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        new_insn
          = MIR_new_insn (ctx,
                          bo_insn->code == MIR_BO || bo_insn->code == MIR_BNO ? MIR_DIV : MIR_UDIV,
                          temp_op1, insn->ops[0], temp_op1);
        MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        new_insn
          = MIR_new_insn (ctx,
                          bo_insn->code == MIR_BO || bo_insn->code == MIR_UBO ? MIR_BNE : MIR_BEQ,
                          bo_insn->ops[0], temp_op1, temp_op2);
        MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_insn);
        if (bo_insn->code == MIR_BO || bo_insn->code == MIR_UBO)
          MIR_insert_insn_before (ctx, curr_func_item, bo_insn, new_label);
        MIR_remove_insn (gen_ctx->ctx, curr_func_item, bo_insn);
        continue;
#endif
      default: break;
      }
    }
    if (insn->data == NULL) {
      if (optimize_level != 0)
        add_new_bb_insn (gen_ctx, insn, bb, TRUE);
      else
        setup_insn_data (gen_ctx, insn, bb);
    }
    if (insn->code == MIR_LADDR) {
      gen_assert (insn->ops[1].mode == MIR_OP_LABEL);
      VARR_PUSH (MIR_insn_t, temp_insns2, insn->ops[1].u.label);
    } else if (insn->code == MIR_JMPI) {
      VARR_PUSH (MIR_insn_t, temp_insns, insn);
      jmpi_p = TRUE;
    }
    nops = MIR_insn_nops (ctx, insn);
    {
      int noreturn_trap_p = noreturn_trap_call_p (insn);
      if (next_insn != NULL
          && (MIR_any_branch_code_p (insn->code) || insn->code == MIR_RET || insn->code == MIR_JRET
              || insn->code == MIR_PRBEQ || insn->code == MIR_PRBNE || noreturn_trap_p
              || next_insn->code == MIR_LABEL)) {
        prev_bb = bb;
        if (next_insn->code == MIR_LABEL && next_insn->data != NULL)
          bb = get_insn_bb (gen_ctx, next_insn);
        else
          bb = create_bb (gen_ctx, next_insn);
        add_new_bb (gen_ctx, bb);
        if (insn->code != MIR_JMP && insn->code != MIR_JMPI && insn->code != MIR_RET
            && insn->code != MIR_JRET && insn->code != MIR_SWITCH && !noreturn_trap_p)
          create_edge (gen_ctx, prev_bb, bb, TRUE, TRUE); /* fall through */
      }
    }
    for (i = 0; i < nops; i++) { /* Transform all ops to var ops */
      op = &insn->ops[i];
      if (op->mode == MIR_OP_REG) {
        op->mode = MIR_OP_VAR;
        op->u.var = op->u.reg == 0 ? MIR_NON_VAR : op->u.reg + MAX_HARD_REG;
      } else if (op->mode == MIR_OP_MEM) {
        op->mode = MIR_OP_VAR_MEM;
        op->u.var_mem.base = op->u.mem.base == 0 ? MIR_NON_VAR : op->u.mem.base + MAX_HARD_REG;
        op->u.var_mem.index = op->u.mem.index == 0 ? MIR_NON_VAR : op->u.mem.index + MAX_HARD_REG;
      }
      if (op->mode == MIR_OP_LABEL) {
        if (op->u.label->data == NULL) create_bb (gen_ctx, op->u.label);
        if (insn->code != MIR_LADDR) {
          label_bb = get_insn_bb (gen_ctx, op->u.label);
          create_edge (gen_ctx, get_insn_bb (gen_ctx, insn), label_bb, FALSE, TRUE);
        }
      } else if (op->mode == MIR_OP_VAR) {
        update_max_var (gen_ctx, op->u.var);
        update_tied_regs (gen_ctx, op->u.var);
      } else if (op->mode == MIR_OP_VAR_MEM) {
        update_max_var (gen_ctx, op->u.var_mem.base);
        update_tied_regs (gen_ctx, op->u.var_mem.base);
        update_max_var (gen_ctx, op->u.var_mem.index);
        update_tied_regs (gen_ctx, op->u.var_mem.index);
      }
    }
  }
  for (MIR_lref_data_t lref = func->first_lref; lref != NULL; lref = lref->next) {
    VARR_PUSH (MIR_insn_t, temp_insns2, lref->label);
    if (lref->label2 != NULL) VARR_PUSH (MIR_insn_t, temp_insns2, lref->label2);
  }
  qsort (VARR_ADDR (MIR_insn_t, temp_insns2), VARR_LENGTH (MIR_insn_t, temp_insns2),
         sizeof (MIR_insn_t), label_cmp);
  for (i = 0; i < VARR_LENGTH (MIR_insn_t, temp_insns); i++) {
    insn = VARR_GET (MIR_insn_t, temp_insns, i);
    gen_assert (insn->code == MIR_JMPI);
    bb = get_insn_bb (gen_ctx, insn);
    MIR_insn_t prev_label = NULL;
    for (j = 0; j < VARR_LENGTH (MIR_insn_t, temp_insns2); j++) {
      insn2 = VARR_GET (MIR_insn_t, temp_insns2, j);
      if (insn2 == prev_label) continue;
      gen_assert (insn2->code == MIR_LABEL);
      prev_label = insn2;
      bb2 = get_insn_bb (gen_ctx, insn2);
      create_edge (gen_ctx, bb, bb2, FALSE, TRUE);
    }
  }
  for (i = 0; i < VARR_LENGTH (MIR_insn_t, temp_insns2); i++) {
    insn = VARR_GET (MIR_insn_t, temp_insns2, i);
    gen_assert (insn->code == MIR_LABEL);
    bb = get_insn_bb (gen_ctx, insn);
    bb->reachable_p = TRUE;
  }
  if (optimize_level > 0) remove_unreachable_bbs (gen_ctx);
  /* Add additional edges with entry and exit */
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    if (bb != entry_bb && DLIST_HEAD (in_edge_t, bb->in_edges) == NULL)
      create_edge (gen_ctx, entry_bb, bb, FALSE, TRUE);
    if (bb != exit_bb && DLIST_HEAD (out_edge_t, bb->out_edges) == NULL)
      create_edge (gen_ctx, bb, exit_bb, FALSE, TRUE);
  }
  enumerate_bbs (gen_ctx);
  VARR_CREATE (reg_info_t, curr_cfg->reg_info, alloc, 128);
  curr_cfg->call_crossed_regs = bitmap_create2 (alloc, curr_cfg->max_var);
}

static void destroy_func_cfg (gen_ctx_t gen_ctx) {
  MIR_insn_t insn;
  bb_insn_t bb_insn;
  bb_t bb, next_bb;

  gen_assert (curr_func_item->item_type == MIR_func_item && curr_func_item->data != NULL);
  for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
       insn = DLIST_NEXT (MIR_insn_t, insn))
    if (optimize_level == 0) {
      gen_assert (insn->data != NULL);
      delete_insn_data (gen_ctx, insn);
    } else {
      bb_insn = insn->data;
      gen_assert (bb_insn != NULL);
      delete_bb_insn (gen_ctx, bb_insn);
    }
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = next_bb) {
    next_bb = DLIST_NEXT (bb_t, bb);
    delete_bb (gen_ctx, bb);
  }
  VARR_DESTROY (reg_info_t, curr_cfg->reg_info);
  bitmap_destroy (curr_cfg->call_crossed_regs);
  gen_free (gen_ctx, curr_func_item->data);
  curr_func_item->data = NULL;
}

static int rpost_cmp (const void *a1, const void *a2) {
  return (int) ((*(const struct bb **) a1)->rpost - (*(const struct bb **) a2)->rpost);
}

static int post_cmp (const void *a1, const void *a2) { return -rpost_cmp (a1, a2); }

DEF_VARR (bb_t);

struct data_flow_ctx {
  VARR (bb_t) * worklist, *pending;
  bitmap_t bb_to_consider;
};

#define worklist gen_ctx->data_flow_ctx->worklist
#define pending gen_ctx->data_flow_ctx->pending
#define bb_to_consider gen_ctx->data_flow_ctx->bb_to_consider

static void solve_dataflow (gen_ctx_t gen_ctx, int forward_p, void (*con_func_0) (bb_t),
                            int (*con_func_n) (gen_ctx_t, bb_t),
                            int (*trans_func) (gen_ctx_t, bb_t)) {
  size_t i, iter;
  bb_t bb, *addr;
  VARR (bb_t) * t;

  VARR_TRUNC (bb_t, worklist, 0);
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    VARR_PUSH (bb_t, worklist, bb);
  VARR_TRUNC (bb_t, pending, 0);
  iter = 0;
  while (VARR_LENGTH (bb_t, worklist) != 0) {
    VARR_TRUNC (bb_t, pending, 0);
    addr = VARR_ADDR (bb_t, worklist);
    qsort (addr, VARR_LENGTH (bb_t, worklist), sizeof (*addr), forward_p ? rpost_cmp : post_cmp);
    bitmap_clear (bb_to_consider);
    for (i = 0; i < VARR_LENGTH (bb_t, worklist); i++) {
      int changed_p = iter == 0;
      edge_t e;

      bb = addr[i];
      if (forward_p) {
        if (DLIST_HEAD (in_edge_t, bb->in_edges) == NULL)
          con_func_0 (bb);
        else
          changed_p |= con_func_n (gen_ctx, bb);
      } else {
        if (DLIST_HEAD (out_edge_t, bb->out_edges) == NULL)
          con_func_0 (bb);
        else
          changed_p |= con_func_n (gen_ctx, bb);
      }
      if (changed_p && trans_func (gen_ctx, bb)) {
        if (forward_p) {
          for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL;
               e = DLIST_NEXT (out_edge_t, e))
            if (bitmap_set_bit_p (bb_to_consider, e->dst->index)) VARR_PUSH (bb_t, pending, e->dst);
        } else {
          for (e = DLIST_HEAD (in_edge_t, bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e))
            if (bitmap_set_bit_p (bb_to_consider, e->src->index)) VARR_PUSH (bb_t, pending, e->src);
        }
      }
    }
    iter++;
    t = worklist;
    worklist = pending;
    pending = t;
  }
}

static void init_data_flow (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  gen_ctx->data_flow_ctx = gen_malloc (gen_ctx, sizeof (struct data_flow_ctx));
  VARR_CREATE (bb_t, worklist, alloc, 0);
  VARR_CREATE (bb_t, pending, alloc, 0);
  bb_to_consider = bitmap_create2 (alloc, 512);
}

static void finish_data_flow (gen_ctx_t gen_ctx) {
  VARR_DESTROY (bb_t, worklist);
  VARR_DESTROY (bb_t, pending);
  bitmap_destroy (bb_to_consider);
  gen_free (gen_ctx, gen_ctx->data_flow_ctx);
  gen_ctx->data_flow_ctx = NULL;
}

/* New Page */

static MIR_insn_t get_insn_label (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t label;

  if (insn->code == MIR_LABEL) return insn;
  label = MIR_new_label (ctx);
  MIR_insert_insn_before (ctx, curr_func_item, insn, label);
  add_new_bb_insn (gen_ctx, label, ((bb_insn_t) insn->data)->bb, FALSE);
  return label;
}

/* Clone hot BBs to cold ones (which are after ret insn) to improve
   optimization opportunities in hot part.  */
static int clone_bbs (gen_ctx_t gen_ctx) {
  const int max_bb_growth_factor = 3;
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t dst_insn, last_dst_insn, new_insn, label, next_insn, after;
  bb_t bb, dst, new_bb;
  edge_t e;
  bb_insn_t bb_insn, dst_bb_insn, next_bb_insn;
  MIR_func_t func = curr_func_item->u.func;
  size_t size, orig_size, len, last_orig_bound;
  int res;

  gen_assert (optimize_level != 0);
  bitmap_clear (temp_bitmap);
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bitmap_set_bit_p (temp_bitmap, bb->index);
    if ((bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns)) == NULL) continue;
    if (bb_insn->insn->code == MIR_RET || bb_insn->insn->code == MIR_JRET) break;
  }
  if (bb == NULL) return FALSE;
  VARR_TRUNC (bb_t, worklist, 0);
  for (bb = DLIST_NEXT (bb_t, bb); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns);
    gen_assert (bb_insn != NULL);
    if (bb_insn->insn->code == MIR_JMP && (e = DLIST_HEAD (out_edge_t, bb->out_edges)) != NULL
        && bitmap_bit_p (temp_bitmap, e->dst->index))
      VARR_PUSH (bb_t, worklist, bb);
  }
  res = FALSE;
  last_orig_bound = VARR_LENGTH (bb_t, worklist);
  orig_size = size = 0;
  while ((len = VARR_LENGTH (bb_t, worklist)) != 0) {
    if (last_orig_bound > len) {
      last_orig_bound = len;
      orig_size = size = DLIST_LENGTH (bb_insn_t, VARR_LAST (bb_t, worklist)->bb_insns);
    }
    bb = VARR_POP (bb_t, worklist);
    e = DLIST_HEAD (out_edge_t, bb->out_edges);
    gen_assert (DLIST_NEXT (out_edge_t, e) == NULL);
    if (e->back_edge_p) continue;
    bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns);
    gen_assert (bb_insn != NULL && bb_insn->insn->code == MIR_JMP);
    dst = e->dst;
    dst_bb_insn = DLIST_TAIL (bb_insn_t, dst->bb_insns);
    if (dst_bb_insn->insn->code == MIR_RET || dst_bb_insn->insn->code == MIR_JRET
        || dst_bb_insn->insn->code == MIR_SWITCH || size > max_bb_growth_factor * orig_size)
      continue;
    res = TRUE;
    DEBUG (2, {
      fprintf (debug_file, "  Cloning from BB%lu into BB%lu:\n", (unsigned long) dst->index,
               (unsigned long) bb->index);
    });
    last_dst_insn = DLIST_TAIL (bb_insn_t, dst->bb_insns)->insn;
    after = DLIST_PREV (MIR_insn_t, bb_insn->insn);
    gen_delete_insn (gen_ctx, bb_insn->insn);
    bb_insn = NULL;
    for (dst_bb_insn = DLIST_HEAD (bb_insn_t, dst->bb_insns); dst_bb_insn != NULL;
         dst_bb_insn = DLIST_NEXT (bb_insn_t, dst_bb_insn)) {
      dst_insn = dst_bb_insn->insn;
      if (dst_insn->code == MIR_LABEL) continue;
      new_insn = MIR_copy_insn (ctx, dst_insn);
      /* we can not use gen_add_insn_xxx becuase of some cases (e.g. bb_insn is the last insn): */
      MIR_insert_insn_after (ctx, curr_func_item, after, new_insn);
      add_new_bb_insn (gen_ctx, new_insn, bb, TRUE);
      after = new_insn;
      DEBUG (2, {
        fprintf (debug_file, "  Adding insn %-5lu",
                 (unsigned long) ((bb_insn_t) new_insn->data)->index);
        MIR_output_insn (ctx, debug_file, new_insn, func, TRUE);
      });
      size++;
    }
    delete_edge (gen_ctx, e);
    gen_assert (last_dst_insn != NULL);
    if (last_dst_insn->code == MIR_JMP) {
      label = last_dst_insn->ops[0].u.label;
      create_edge (gen_ctx, bb, ((bb_insn_t) label->data)->bb, FALSE, TRUE);
      if (bitmap_bit_p (temp_bitmap, ((bb_insn_t) label->data)->index))
        VARR_PUSH (bb_t, worklist, bb);
    } else if (!MIR_branch_code_p (last_dst_insn->code)) {
      next_insn = DLIST_NEXT (MIR_insn_t, last_dst_insn);
      next_bb_insn = next_insn->data;
      gen_assert (next_insn->code == MIR_LABEL);
      new_insn = MIR_new_insn (ctx, MIR_JMP, MIR_new_label_op (ctx, next_insn));
      MIR_insert_insn_after (ctx, curr_func_item, after, new_insn);
      add_new_bb_insn (gen_ctx, new_insn, bb, TRUE);
      if (bitmap_bit_p (temp_bitmap, next_bb_insn->index)) VARR_PUSH (bb_t, worklist, bb);
      create_edge (gen_ctx, bb, ((bb_insn_t) next_insn->data)->bb, FALSE, TRUE);
    } else {
      label = get_insn_label (gen_ctx, DLIST_NEXT (MIR_insn_t, last_dst_insn)); /* fallthrough */
      new_insn = MIR_new_insn (ctx, MIR_JMP, MIR_new_label_op (ctx, label));
      MIR_insert_insn_after (ctx, curr_func_item, after, new_insn);
      new_bb = create_bb (gen_ctx, new_insn);
      insert_new_bb_after (gen_ctx, bb, new_bb);
      if (bitmap_bit_p (temp_bitmap, ((bb_insn_t) label->data)->bb->index))
        VARR_PUSH (bb_t, worklist, new_bb);
      create_edge (gen_ctx, bb, new_bb, TRUE, TRUE); /* fall through */
      create_edge (gen_ctx, bb, ((bb_insn_t) last_dst_insn->ops[0].u.label->data)->bb, FALSE,
                   TRUE); /* branch */
      create_edge (gen_ctx, new_bb, ((bb_insn_t) label->data)->bb, FALSE, TRUE);
    }
    DEBUG (2, {
      fprintf (debug_file, "  Result BB%lu:\n", (unsigned long) bb->index);
      output_in_edges (gen_ctx, bb);
      output_out_edges (gen_ctx, bb);
      for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
           bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
        fprintf (debug_file, "  %-5lu", (unsigned long) bb_insn->index);
        MIR_output_insn (ctx, debug_file, bb_insn->insn, func, TRUE);
      }
    });
  }
  if (res) {
    remove_unreachable_bbs (gen_ctx);
    enumerate_bbs (gen_ctx);
  }
  return res;
}

/* New Page */

/* Building SSA.  First we build optimized maximal SSA, then we minimize it
   getting minimal SSA for reducible CFGs. There are two SSA representations:

   1. Def pointers only:

      phi|insn: out:v1, in, in
                       ^
                       |
      phi|insn: out, in:v1, ...

   2. Def-use chains (we don't use mir-lists to use less memory):

      phi|insn: out:v1, in, in
                    | (op.data)
                    V
                  ssa_edge (next_use)---------------> ssa_edge
                       ^                                ^
                       | (op.data)                      | (op.data)
      phi|insn: out, in:v1, ...        phi|insn: out, in:v1, ...

*/

typedef struct ssa_edge *ssa_edge_t;

struct ssa_edge {
  bb_insn_t use, def;
  char flag;
  uint16_t def_op_num;
  uint32_t use_op_num;
  ssa_edge_t prev_use, next_use; /* of the same def: we have only head in op.data */
};

typedef struct def_tab_el {
  bb_t bb;       /* table key */
  MIR_reg_t reg; /* another key */
  bb_insn_t def;
} def_tab_el_t;
DEF_HTAB (def_tab_el_t);

DEF_VARR (ssa_edge_t);
DEF_VARR (size_t);
DEF_VARR (char);

struct ssa_ctx {
  /* Different fake insns: defining undef, initial arg values. They are not in insn lists. */
  VARR (bb_insn_t) * arg_bb_insns, *undef_insns;
  VARR (bb_insn_t) * phis, *deleted_phis;
  HTAB (def_tab_el_t) * def_tab; /* reg,bb -> insn defining reg  */
  /* Semi-pruned SSA: only non-local regs need φs (used outside a unique def
     block, or defined in more than one block).  Local-only regs are handled by
     in-block def_tab ordering without φ placement. */
  bitmap_t non_local_regs;
  /* used for renaming: */
  VARR (ssa_edge_t) * ssa_edges_to_process;
  VARR (size_t) * curr_reg_indexes;
  VARR (char) * reg_name;
};

#define arg_bb_insns gen_ctx->ssa_ctx->arg_bb_insns
#define undef_insns gen_ctx->ssa_ctx->undef_insns
#define phis gen_ctx->ssa_ctx->phis
#define deleted_phis gen_ctx->ssa_ctx->deleted_phis
#define def_tab gen_ctx->ssa_ctx->def_tab
#define non_local_regs gen_ctx->ssa_ctx->non_local_regs
#define ssa_edges_to_process gen_ctx->ssa_ctx->ssa_edges_to_process
#define curr_reg_indexes gen_ctx->ssa_ctx->curr_reg_indexes
#define reg_name gen_ctx->ssa_ctx->reg_name

static htab_hash_t def_tab_el_hash (def_tab_el_t el, void *arg MIR_UNUSED) {
  return (htab_hash_t) mir_hash_finish (
    mir_hash_step (mir_hash_step (mir_hash_init (0x33), (uint64_t) el.bb), (uint64_t) el.reg));
}

static int def_tab_el_eq (def_tab_el_t el1, def_tab_el_t el2, void *arg MIR_UNUSED) {
  return el1.reg == el2.reg && el1.bb == el2.bb;
}

static MIR_insn_code_t get_move_code (MIR_type_t type) {
  return (type == MIR_T_F    ? MIR_FMOV
          : type == MIR_T_D  ? MIR_DMOV
          : type == MIR_T_LD ? MIR_LDMOV
                             : MIR_MOV);
}

static bb_insn_t get_fake_insn (gen_ctx_t gen_ctx, VARR (bb_insn_t) * fake_insns, MIR_reg_t reg) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_type_t type;
  MIR_op_t op;
  MIR_insn_t insn;
  bb_insn_t bb_insn;
  bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); /* enter bb */

  gen_assert (bb->index == 0); /* enter bb */
  op = _MIR_new_var_op (ctx, reg);
  while (VARR_LENGTH (bb_insn_t, fake_insns) <= reg) VARR_PUSH (bb_insn_t, fake_insns, NULL);
  if ((bb_insn = VARR_GET (bb_insn_t, fake_insns, reg)) == NULL) {
    gen_assert (reg > MAX_HARD_REG);
    type = MIR_reg_type (ctx, reg - MAX_HARD_REG, curr_func_item->u.func);
    insn = MIR_new_insn (ctx, get_move_code (type), op, op);
    bb_insn = create_bb_insn (gen_ctx, insn, bb);
    VARR_SET (bb_insn_t, fake_insns, reg, bb_insn);
  }
  return bb_insn;
}

static int fake_insn_p (bb_insn_t bb_insn) { return bb_insn->bb->index == 0; /* enter bb */ }

static bb_insn_t redundant_phi_def (gen_ctx_t gen_ctx, bb_insn_t phi, int *def_op_num_ref) {
  bb_insn_t def, same = NULL;

  *def_op_num_ref = 0;
  for (size_t op_num = 1; op_num < phi->insn->nops; op_num++) { /* check input defs: */
    def = phi->insn->ops[op_num].data;
    if (def == same || def == phi) continue;
    if (same != NULL) return NULL;
    same = def;
  }
  gen_assert (phi->insn->ops[0].mode == MIR_OP_VAR);
  if (same == NULL) same = get_fake_insn (gen_ctx, undef_insns, phi->insn->ops[0].u.var);
  return same;
}

static bb_insn_t create_phi (gen_ctx_t gen_ctx, bb_t bb, MIR_op_t op) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t phi_insn;
  bb_insn_t bb_insn, phi;
  size_t len = DLIST_LENGTH (in_edge_t, bb->in_edges) + 1; /* output and inputs */

  VARR_TRUNC (MIR_op_t, temp_ops, 0);
  while (VARR_LENGTH (MIR_op_t, temp_ops) < len) VARR_PUSH (MIR_op_t, temp_ops, op);
  phi_insn = MIR_new_insn_arr (ctx, MIR_PHI, len, VARR_ADDR (MIR_op_t, temp_ops));
  bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns);
  if (bb_insn->insn->code == MIR_LABEL) {
    gen_add_insn_after (gen_ctx, bb_insn->insn, phi_insn);
  } else {
    gen_add_insn_before (gen_ctx, bb_insn->insn, phi_insn);
  }
  phi_insn->ops[0].data = phi = phi_insn->data;
  return phi;
}

static MIR_insn_t get_last_bb_phi_insn (MIR_insn_t phi_insn) {
  MIR_insn_t curr_insn, next_insn;
  bb_t bb = ((bb_insn_t) phi_insn->data)->bb;

  gen_assert (phi_insn->code == MIR_PHI);
  for (curr_insn = phi_insn;
       (next_insn = DLIST_NEXT (MIR_insn_t, curr_insn)) != NULL
       && ((bb_insn_t) next_insn->data)->bb == bb && next_insn->code == MIR_PHI;
       curr_insn = next_insn);
  return curr_insn;
}

/* Semi-pruned SSA construction (multi-def vars only get φs).
 *
 * Multi-def path matches classic MIR: create φ at multi-pred BBs, defer
 * operand fill to add_phi_operands (second pass).  Semi-pruning alone stops
 * the OOM: single-def vars never call create_phi.
 *
 * Single-def multi-pred path must still break CFG cycles with a provisional
 * def_tab entry (otherwise get_def loops forever on back edges).
 */
static bb_insn_t get_def (gen_ctx_t gen_ctx, MIR_reg_t reg, bb_t bb) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_t src;
  bb_insn_t def, same;
  def_tab_el_t el, tab_el;
  MIR_op_t op;
  edge_t in_edge;
  size_t npreds;
  int needs_phi_p = bitmap_bit_p (non_local_regs, reg);

  el.bb = bb;
  el.reg = reg;
  if (HTAB_DO (def_tab_el_t, def_tab, el, HTAB_FIND, tab_el)) return tab_el.def;

  npreds = DLIST_LENGTH (in_edge_t, bb->in_edges);
  if (npreds == 0) return get_fake_insn (gen_ctx, undef_insns, reg);
  if (npreds == 1) {
    src = DLIST_HEAD (in_edge_t, bb->in_edges)->src;
    if (src->index == 0) /* enter bb: args */
      return get_fake_insn (gen_ctx, arg_bb_insns, reg);
    return get_def (gen_ctx, reg, src);
  }

  if (!needs_phi_p) {
    /* No φ for local-only vars.  Provisional entry breaks loops among multi-pred BBs. */
    el.def = get_fake_insn (gen_ctx, undef_insns, reg);
    HTAB_DO (def_tab_el_t, def_tab, el, HTAB_INSERT, tab_el);
    same = NULL;
    for (in_edge = DLIST_HEAD (in_edge_t, bb->in_edges); in_edge != NULL;
         in_edge = DLIST_NEXT (in_edge_t, in_edge)) {
      def = get_def (gen_ctx, reg, in_edge->src);
      if (same == NULL)
        same = def;
      else if (fake_insn_p (same) && !fake_insn_p (def))
        same = def;
    }
    if (same == NULL) same = get_fake_insn (gen_ctx, arg_bb_insns, reg);
    el.def = same;
    HTAB_DO (def_tab_el_t, def_tab, el, HTAB_REPLACE, tab_el);
    return same;
  }

  /* Multi-def, multi-pred: classic MIR — φ now, fill operands in 2nd pass. */
  op = _MIR_new_var_op (ctx, reg);
  el.def = create_phi (gen_ctx, bb, op);
  HTAB_DO (def_tab_el_t, def_tab, el, HTAB_INSERT, tab_el);
  VARR_PUSH (bb_insn_t, phis, el.def);
  return el.def;
}

static void add_phi_operands (gen_ctx_t gen_ctx, MIR_reg_t reg, bb_insn_t phi) {
  size_t nop = 1;
  bb_insn_t def;
  edge_t in_edge;

  for (in_edge = DLIST_HEAD (in_edge_t, phi->bb->in_edges); in_edge != NULL;
       in_edge = DLIST_NEXT (in_edge_t, in_edge)) {
    def = get_def (gen_ctx, reg, in_edge->src);
    phi->insn->ops[nop++].data = def;
  }
}

static bb_insn_t skip_redundant_phis (bb_insn_t def) {
  bb_insn_t root = def, next;

  while (root->insn->code == MIR_PHI && root != root->insn->ops[0].data)
    root = root->insn->ops[0].data;
  /* Path compression.  ops[0].data is a union-find parent link here: create_phi
     makes a new phi its own root, and a phi found redundant is repointed at its
     replacement.  Collapsing the traversed chain onto the root keeps the meaning
     identical but turns later lookups into O(1).  minimize_ssa re-walks these
     chains for every phi operand on every iteration of its fixpoint loop, so
     without compression the walks dominate SSA construction on big functions. */
  while (def != root && def->insn->code == MIR_PHI) {
    next = def->insn->ops[0].data;
    if (next == def) break; /* a root: leave it alone */
    def->insn->ops[0].data = root;
    def = next;
  }
  return root;
}

static void minimize_ssa (gen_ctx_t gen_ctx, size_t insns_num) {
  MIR_insn_t insn;
  bb_insn_t phi, def;
  size_t i, j, saved_bound;
  int op_num, change_p;
  MIR_reg_t var;
  insn_var_iterator_t iter;

  VARR_TRUNC (bb_insn_t, deleted_phis, 0);
  /* Process phis from newest to oldest.  Removing trivial phis is a monotone
     fixpoint, so the final set is independent of visiting order -- but the order
     decides how many sweeps it takes.  Phis are appended as they are created,
     and a phi's operands are usually defined by phis created before it, so the
     creation order makes each sweep resolve only one link of a chain.  Walking
     newest-first collapses whole chains per sweep: on the SQLite amalgamation
     this cut inner phi visits from 117.4M to 7.7M (50.3 -> 3.3 visits per phi)
     and the worst function from 515 sweeps to 65, with an identical result
     (2,288,897 phis removed either way). */
  { size_t a = 0, b = VARR_LENGTH (bb_insn_t, phis);
    bb_insn_t *pa = VARR_ADDR (bb_insn_t, phis), tmp;
    if (b > 0)
      for (b--; a < b; a++, b--) { tmp = pa[a]; pa[a] = pa[b]; pa[b] = tmp; }
  }
  do {
    change_p = FALSE;
    saved_bound = 0;
    for (i = 0; i < VARR_LENGTH (bb_insn_t, phis); i++) {
      phi = VARR_GET (bb_insn_t, phis, i);
      for (j = 1; j < phi->insn->nops; j++)
        phi->insn->ops[j].data = skip_redundant_phis (phi->insn->ops[j].data);
      if ((def = redundant_phi_def (gen_ctx, phi, &op_num)) == NULL) {
        VARR_SET (bb_insn_t, phis, saved_bound++, phi);
        continue;
      }
      phi->insn->ops[0].data = def;
      gen_assert (phi != def);
      VARR_PUSH (bb_insn_t, deleted_phis, phi);
      change_p = TRUE;
    }
    VARR_TRUNC (bb_insn_t, phis, saved_bound);
  } while (change_p);
  DEBUG (2, {
    fprintf (debug_file, "Minimizing SSA phis: from %ld to %ld phis (non-phi insns %ld)\n",
             (long) VARR_LENGTH (bb_insn_t, deleted_phis) + (long) VARR_LENGTH (bb_insn_t, phis),
             (long) VARR_LENGTH (bb_insn_t, phis), (long) insns_num);
  });
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn_t bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      insn = bb_insn->insn;
      FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
        if (insn->ops[op_num].data == NULL) continue;
        insn->ops[op_num].data = skip_redundant_phis (insn->ops[op_num].data);
      }
    }
  for (i = 0; i < VARR_LENGTH (bb_insn_t, deleted_phis); i++) {
    phi = VARR_GET (bb_insn_t, deleted_phis, i);
    gen_delete_insn (gen_ctx, phi->insn);
  }
  for (i = 0; i < VARR_LENGTH (bb_insn_t, phis); i++) {
    phi = VARR_GET (bb_insn_t, phis, i);
    phi->insn->ops[0].data = NULL;
  }
}

#if !MIR_NO_GEN_DEBUG
static void print_op_data (gen_ctx_t gen_ctx, void *op_data, bb_insn_t from) {
  ssa_edge_t se;

  if (op_data == NULL) {
    fprintf (debug_file, "_");
  } else if ((se = op_data)->def != from) {
    fprintf (debug_file, "%d", se->def->index);
  } else {
    for (; se != NULL; se = se->next_use)
      fprintf (debug_file, "%s%d", se == op_data ? "(" : ", ", se->use->index);
    fprintf (debug_file, ")");
  }
}
#endif

static ssa_edge_t add_ssa_edge_1 (gen_ctx_t gen_ctx, bb_insn_t def, int def_op_num, bb_insn_t use,
                                  int use_op_num, int dup_p MIR_UNUSED) {
  MIR_op_t *op_ref;
  ssa_edge_t ssa_edge = gen_malloc (gen_ctx, sizeof (struct ssa_edge));

  gen_assert (use_op_num >= 0 && def_op_num >= 0 && def_op_num < (1 << 16));
  gen_assert (def->insn->code != MIR_CALL || def_op_num != 0);
  ssa_edge->flag = FALSE;
  ssa_edge->def = def;
  ssa_edge->def_op_num = def_op_num;
  ssa_edge->use = use;
  ssa_edge->use_op_num = use_op_num;
  gen_assert (dup_p || use->insn->ops[use_op_num].data == NULL);
  use->insn->ops[use_op_num].data = ssa_edge;
  op_ref = &def->insn->ops[def_op_num];
  ssa_edge->next_use = op_ref->data;
  if (ssa_edge->next_use != NULL) ssa_edge->next_use->prev_use = ssa_edge;
  ssa_edge->prev_use = NULL;
  op_ref->data = ssa_edge;
  return ssa_edge;
}

static ssa_edge_t add_ssa_edge (gen_ctx_t gen_ctx, bb_insn_t def, int def_op_num, bb_insn_t use,
                                int use_op_num) {
  return add_ssa_edge_1 (gen_ctx, def, def_op_num, use, use_op_num, FALSE);
}

static ssa_edge_t add_ssa_edge_dup (gen_ctx_t gen_ctx, bb_insn_t def, int def_op_num, bb_insn_t use,
                                    int use_op_num) {
  return add_ssa_edge_1 (gen_ctx, def, def_op_num, use, use_op_num, TRUE);
}

static void free_ssa_edge (gen_ctx_t gen_ctx, ssa_edge_t ssa_edge) { gen_free (gen_ctx, ssa_edge); }

static void remove_ssa_edge (gen_ctx_t gen_ctx, ssa_edge_t ssa_edge) {
  MIR_op_t *use_op;

  if (ssa_edge->prev_use != NULL) {
    ssa_edge->prev_use->next_use = ssa_edge->next_use;
  } else {
    MIR_op_t *op_ref = &ssa_edge->def->insn->ops[ssa_edge->def_op_num];
    gen_assert (op_ref->data == ssa_edge);
    op_ref->data = ssa_edge->next_use;
  }
  if (ssa_edge->next_use != NULL) ssa_edge->next_use->prev_use = ssa_edge->prev_use;
  /* A VAR_MEM operand stores only one use-side edge for both base and index
     (add_ssa_edge_dup overwrites .data).  Clearing is skippable when this
     edge is the overwritten one; the def-side is already unlinked. */
  use_op = &ssa_edge->use->insn->ops[ssa_edge->use_op_num];
  if (use_op->data == ssa_edge) {
    use_op->data = NULL;
  }
  /* else: stale use-list entry (VAR_MEM base+index share one .data slot, or a
     conventional-SSA copy left a superseded edge).  Def-side is unlinked. */
  free_ssa_edge (gen_ctx, ssa_edge);
}

static void remove_insn_ssa_edges (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  ssa_edge_t ssa_edge;
  for (size_t i = 0; i < insn->nops; i++) {
    /* output operand refers to chain of ssa edges -- remove them all: */
    while ((ssa_edge = insn->ops[i].data) != NULL) remove_ssa_edge (gen_ctx, ssa_edge);
  }
}

static void change_ssa_edge_list_def (ssa_edge_t list, bb_insn_t new_bb_insn,
                                      unsigned new_def_op_num, MIR_reg_t reg, MIR_reg_t new_reg) {
  gen_assert (new_reg > MAX_HARD_REG);
  for (ssa_edge_t se = list; se != NULL; se = se->next_use) {
    se->def = new_bb_insn;
    se->def_op_num = new_def_op_num;
    if (new_reg != MIR_NON_VAR) {
      MIR_op_t *op_ref = &se->use->insn->ops[se->use_op_num];
      if (op_ref->mode == MIR_OP_VAR) {
        if (op_ref->u.var == reg) op_ref->u.var = new_reg;
      } else {
        gen_assert (op_ref->mode == MIR_OP_VAR_MEM);
        if (op_ref->u.var_mem.base == reg) op_ref->u.var_mem.base = new_reg;
        if (op_ref->u.var_mem.index == reg) op_ref->u.var_mem.index = new_reg;
      }
    }
  }
}

static void redirect_def (gen_ctx_t gen_ctx, MIR_insn_t insn, MIR_insn_t by, int def_use_ssa_p) {
#ifndef NDEBUG
  int out_p, by_out_p;
  MIR_insn_op_mode (gen_ctx->ctx, insn, 0, &out_p);
  MIR_insn_op_mode (gen_ctx->ctx, by, 0, &by_out_p);
  gen_assert (insn->ops[0].mode == MIR_OP_VAR && by->ops[0].mode == MIR_OP_VAR
              && (def_use_ssa_p || insn->ops[0].u.var == by->ops[0].u.var)
              && !MIR_call_code_p (insn->code) && out_p && by_out_p);
#endif
  by->ops[0].data = insn->ops[0].data;
  insn->ops[0].data = NULL; /* make redundant insn having no uses */
  change_ssa_edge_list_def (by->ops[0].data, by->data, 0, insn->ops[0].u.var, by->ops[0].u.var);
  if (def_use_ssa_p) {
    gen_assert (move_p (by) && insn->ops[0].mode == MIR_OP_VAR && by->ops[1].mode == MIR_OP_VAR
                && insn->ops[0].u.var == by->ops[1].u.var);
    add_ssa_edge (gen_ctx, insn->data, 0, by->data, 1);
  }
}

static int get_var_def_op_num (gen_ctx_t gen_ctx, MIR_reg_t var, MIR_insn_t insn) {
  int op_num;
  MIR_reg_t insn_var;
  insn_var_iterator_t iter;

  FOREACH_OUT_INSN_VAR (gen_ctx, iter, insn, insn_var, op_num) {
    if (var == insn_var) return op_num;
  }
  gen_assert (FALSE);
  return -1;
}

static void process_insn_inputs_for_ssa_def_use_repr (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  MIR_insn_t insn = bb_insn->insn;
  bb_insn_t def;
  int op_num;
  MIR_reg_t var;
  insn_var_iterator_t iter;

  FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
    if (var <= MAX_HARD_REG) continue;
    def = insn->ops[op_num].data;
    gen_assert (def != NULL);
    insn->ops[op_num].data = NULL;
    add_ssa_edge (gen_ctx, def, get_var_def_op_num (gen_ctx, var, def->insn), bb_insn, op_num);
  }
}

static void make_ssa_def_use_repr (gen_ctx_t gen_ctx) {
  bb_insn_t bb_insn;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
      process_insn_inputs_for_ssa_def_use_repr (gen_ctx, bb_insn);
}

static void ssa_delete_insn (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  remove_insn_ssa_edges (gen_ctx, insn);
  gen_delete_insn (gen_ctx, insn);
}

static MIR_reg_t get_new_reg (gen_ctx_t gen_ctx, MIR_reg_t old_reg, int sep, size_t index) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_type_t type = MIR_reg_type (ctx, old_reg - MAX_HARD_REG, func);
  const char *name = MIR_reg_name (ctx, old_reg - MAX_HARD_REG, func);
  const char *hard_reg_name = MIR_reg_hard_reg_name (ctx, old_reg - MAX_HARD_REG, func);
  char ind_str[30];
  MIR_reg_t new_reg;

  VARR_TRUNC (char, reg_name, 0);
  VARR_PUSH_ARR (char, reg_name, name, strlen (name));
  VARR_PUSH (char, reg_name, sep);
  snprintf (ind_str, sizeof (ind_str), "%lu",
            (unsigned long) index); /* ??? should be enough to unique */
  VARR_PUSH_ARR (char, reg_name, ind_str, strlen (ind_str) + 1);
  if (hard_reg_name == NULL) {
    new_reg = MIR_new_func_reg (ctx, func, type, VARR_ADDR (char, reg_name)) + MAX_HARD_REG;
  } else {
    new_reg = (MIR_new_global_func_reg (ctx, func, type, VARR_ADDR (char, reg_name), hard_reg_name)
               + MAX_HARD_REG);
    bitmap_set_bit_p (tied_regs, new_reg);
  }
  update_max_var (gen_ctx, new_reg);
  return new_reg;
}

static int push_to_rename (gen_ctx_t gen_ctx, ssa_edge_t ssa_edge) {
  if (ssa_edge->flag) return FALSE;
  VARR_PUSH (ssa_edge_t, ssa_edges_to_process, ssa_edge);
  ssa_edge->flag = TRUE;
  DEBUG (2, {
    fprintf (debug_file, "     Adding ssa edge: def %lu:%d -> use %lu:%d:\n      ",
             (unsigned long) ssa_edge->def->index, ssa_edge->def_op_num,
             (unsigned long) ssa_edge->use->index, ssa_edge->use_op_num);
    print_bb_insn (gen_ctx, ssa_edge->def, FALSE);
    fprintf (debug_file, "     ");
    print_bb_insn (gen_ctx, ssa_edge->use, FALSE);
  });
  return TRUE;
}

static int pop_to_rename (gen_ctx_t gen_ctx, ssa_edge_t *ssa_edge) {
  if (VARR_LENGTH (ssa_edge_t, ssa_edges_to_process) == 0) return FALSE;
  *ssa_edge = VARR_POP (ssa_edge_t, ssa_edges_to_process);
  return TRUE;
}

static void process_insn_to_rename (gen_ctx_t gen_ctx, MIR_insn_t insn, int op_num) {
  for (ssa_edge_t curr_edge = insn->ops[op_num].data; curr_edge != NULL;
       curr_edge = curr_edge->next_use)
    push_to_rename (gen_ctx, curr_edge);
}

static MIR_reg_t get_new_ssa_reg (gen_ctx_t gen_ctx, MIR_reg_t reg, int sep, int new_p) {
  size_t reg_index;

  while (VARR_LENGTH (size_t, curr_reg_indexes) <= reg) VARR_PUSH (size_t, curr_reg_indexes, 0);
  reg_index = VARR_GET (size_t, curr_reg_indexes, reg);
  VARR_SET (size_t, curr_reg_indexes, reg, reg_index + 1);
  return reg_index == 0 && !new_p ? MIR_NON_VAR : get_new_reg (gen_ctx, reg, sep, reg_index);
}

static void rename_bb_insn (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  int op_num;
  MIR_reg_t var, reg, new_reg;
  MIR_insn_t insn, def_insn, use_insn;
  ssa_edge_t ssa_edge;
  insn_var_iterator_t iter;

  insn = bb_insn->insn;
  FOREACH_OUT_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
    if (var <= MAX_HARD_REG) continue;
    ssa_edge = insn->ops[op_num].data;
    if (ssa_edge != NULL && ssa_edge->flag) continue; /* already processed */
    DEBUG (2, {
      fprintf (debug_file, "  Start def insn %-5lu", (long unsigned) bb_insn->index);
      print_bb_insn (gen_ctx, bb_insn, FALSE);
    });
    reg = var;
    new_reg = get_new_ssa_reg (gen_ctx, reg, '@', FALSE);
    if (ssa_edge == NULL) { /* special case: unused output */
      if (new_reg != MIR_NON_VAR)
        rename_op_reg (gen_ctx, &insn->ops[op_num], reg, new_reg, insn, TRUE);
      continue;
    }
    VARR_TRUNC (ssa_edge_t, ssa_edges_to_process, 0);
    process_insn_to_rename (gen_ctx, insn, op_num);
    if (new_reg != MIR_NON_VAR) {
      while (pop_to_rename (gen_ctx, &ssa_edge)) {
        def_insn = ssa_edge->def->insn;
        use_insn = ssa_edge->use->insn;
        rename_op_reg (gen_ctx, &def_insn->ops[ssa_edge->def_op_num], reg, new_reg, def_insn, TRUE);
        rename_op_reg (gen_ctx, &use_insn->ops[ssa_edge->use_op_num], reg, new_reg, use_insn, TRUE);
      }
    }
  }
}

static void rename_regs (gen_ctx_t gen_ctx) {
  bb_insn_t bb_insn;
  int op_num;
  MIR_reg_t var;
  MIR_insn_t insn;
  ssa_edge_t ssa_edge;
  insn_var_iterator_t iter;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) { /* clear all ssa edge flags */
      insn = bb_insn->insn;
      FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
        if (var <= MAX_HARD_REG || MIR_addr_code_p (insn->code)) continue;
        ssa_edge = insn->ops[op_num].data;
        ssa_edge->flag = FALSE;
      }
    }
  /* Process arg insns first to have first use of reg in the program with zero index.
     We need this because machinize for args will use reg with zero index: */
  for (size_t i = 0; i < VARR_LENGTH (bb_insn_t, arg_bb_insns); i++)
    if ((bb_insn = VARR_GET (bb_insn_t, arg_bb_insns, i)) != NULL)
      rename_bb_insn (gen_ctx, bb_insn);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
      rename_bb_insn (gen_ctx, bb_insn);
}

static void process_bb_insn_for_ssa (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  bb_t bb = bb_insn->bb;
  bb_insn_t def;
  int op_num;
  MIR_reg_t var, reg;
  def_tab_el_t el;
  insn_var_iterator_t iter;

  FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
    gen_assert (var > MAX_HARD_REG);
    reg = var;
    def = get_def (gen_ctx, reg, bb);
    bb_insn->insn->ops[op_num].data = def;
  }
  FOREACH_OUT_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
    reg = var;
    el.bb = bb;
    el.reg = reg;
    el.def = bb_insn;
    HTAB_DO (def_tab_el_t, def_tab, el, HTAB_REPLACE, el);
  }
}

static void collect_semi_pruned_defs (gen_ctx_t gen_ctx) {
  /* Mark non-local vars (Briggs semi-pruned without full liveness): a reg needs
     φ placement if defined in more than one BB, or used in a BB other than its
     sole defining BB.  Purely local regs never need φs. */
  MIR_reg_t max_var = get_max_var (gen_ctx), var;
  size_t i;
  int op_num;
  bb_insn_t bb_insn;
  insn_var_iterator_t iter;
  size_t *def_bb; /* def_bb[v] = bb->index+1, 0=none, (size_t)-1=multi-BB */
  size_t n = (size_t) max_var + 1;

  def_bb = gen_malloc (gen_ctx, n * sizeof (size_t));
  memset (def_bb, 0, n * sizeof (size_t));
  bitmap_clear (non_local_regs);

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    size_t bbi = (size_t) bb->index + 1;
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      if (bb_insn->insn->code == MIR_PHI || bb_insn->insn->code == MIR_LABEL) continue;
      FOREACH_OUT_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
        if (var <= MAX_HARD_REG || var > max_var) continue;
        if (def_bb[var] == 0)
          def_bb[var] = bbi;
        else if (def_bb[var] != bbi)
          def_bb[var] = (size_t) -1;
      }
    }
  }
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    size_t bbi = (size_t) bb->index + 1;
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      if (bb_insn->insn->code == MIR_PHI || bb_insn->insn->code == MIR_LABEL) continue;
      FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
        if (var <= MAX_HARD_REG || var > max_var) continue;
        if (def_bb[var] == (size_t) -1 || (def_bb[var] != 0 && def_bb[var] != bbi))
          bitmap_set_bit_p (non_local_regs, var);
      }
    }
  }
  for (i = MAX_HARD_REG + 1; i <= max_var; i++)
    if (def_bb[i] == (size_t) -1) bitmap_set_bit_p (non_local_regs, i);
  /* Args carry an implicit definition at the entry BB, so any explicit def makes
     the arg multi-def even when the def and all its uses sit in one BB (e.g. a
     loop param updated in the loop header).  Without this no phi is created and
     the uses wrongly read the entry value on every iteration (dbra-1.c). */
  {
    MIR_reg_t last_arg = MAX_HARD_REG + curr_func_item->u.func->nargs;

    if (last_arg > max_var) last_arg = max_var;
    for (i = MAX_HARD_REG + 1; i <= last_arg; i++)
      if (def_bb[i] != 0) bitmap_set_bit_p (non_local_regs, i);
  }

  if (gen_profile_enabled ()) {
    size_t nl = 0, loc = 0;
    for (i = MAX_HARD_REG + 1; i <= max_var; i++) {
      if (bitmap_bit_p (non_local_regs, i))
        nl++;
      else if (def_bb[i] != 0)
        loc++;
    }
    fprintf (stderr, "  PROF   semi-pruned: non_local=%zu local_only=%zu max_var=%u\n", nl, loc,
             (unsigned) max_var);
    fflush (stderr);
  }
  gen_free (gen_ctx, def_bb);
}

typedef struct ssa_undo_el {
  MIR_reg_t reg;
  bb_insn_t prev_def;
} ssa_undo_el_t;

typedef struct ssa_dfs_frame {
  int bb_rpo;
  int next_child;
  size_t undo_mark;
} ssa_dfs_frame_t;

/* Cytron et al. / Cooper-Harvey-Kennedy semi-pruned SSA construction.
   Replaces the old backward-flooding get_def/add_phi_operands pass which
   created O(V * BBs) redundant phis (e.g. 126k phis to keep 116 on
   sqlite3WhereBegin at -O3, taking 4.6s).  Computing immediate dominators,
   dominance frontiers, and wiring uses/phis in a single dominator-tree DFS
   builds exact minimal semi-pruned SSA in near-linear time. */
static void build_ssa (gen_ctx_t gen_ctx, int rename_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_t bb;
  bb_insn_t bb_insn;
  size_t i, insns_num = 0, n_reach = 0, max_bb_idx = 0;
  MIR_reg_t max_var = get_max_var (gen_ctx), var;
  size_t n_vars = (size_t) max_var + 1;
  int op_num;
  insn_var_iterator_t iter;
  double _pt;

  gen_assert (VARR_LENGTH (bb_insn_t, arg_bb_insns) == 0
              && VARR_LENGTH (bb_insn_t, undef_insns) == 0);
  VARR_TRUNC (bb_insn_t, phis, 0);

  /* 1. Dense RPO numbering for reachable BBs (rpost > 0). */
  _pt = real_usec_time ();
  VARR_TRUNC (bb_t, worklist, 0);
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    if (bb->index >= max_bb_idx) max_bb_idx = bb->index + 1;
    if (bb->rpost > 0) VARR_PUSH (bb_t, worklist, bb);
  }
  n_reach = VARR_LENGTH (bb_t, worklist);
  qsort (VARR_ADDR (bb_t, worklist), n_reach, sizeof (bb_t), rpost_cmp);
  bb_t *rpo_bbs = VARR_ADDR (bb_t, worklist);

  int *rpo_of = gen_malloc (gen_ctx, max_bb_idx * sizeof (int));
  for (i = 0; i < max_bb_idx; i++) rpo_of[i] = -1;
  for (i = 0; i < n_reach; i++) rpo_of[rpo_bbs[i]->index] = (int) i;

  /* 2. Immediate dominators via Cooper-Harvey-Kennedy (2001). */
  int *idom = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  for (i = 0; i < n_reach; i++) idom[i] = -1;
  if (n_reach > 0) idom[0] = 0;
  for (int changed = TRUE; changed;) {
    changed = FALSE;
    for (size_t b = 1; b < n_reach; b++) {
      int new_idom = -1;
      for (edge_t e = DLIST_HEAD (in_edge_t, rpo_bbs[b]->in_edges); e != NULL;
           e = DLIST_NEXT (in_edge_t, e)) {
        int p = rpo_of[e->src->index];
        if (p < 0 || idom[p] < 0) continue;
        if (new_idom < 0) {
          new_idom = p;
        } else {
          int f1 = p, f2 = new_idom;
          while (f1 != f2) {
            while (f1 > f2) f1 = idom[f1];
            while (f2 > f1) f2 = idom[f2];
          }
          new_idom = f1;
        }
      }
      if (new_idom >= 0 && idom[b] != new_idom) {
        idom[b] = new_idom;
        changed = TRUE;
      }
    }
  }

  /* 3. Dominator tree children lists (ascending RPO order). */
  int *dom_head = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  int *dom_next = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  for (i = 0; i < n_reach; i++) dom_head[i] = dom_next[i] = -1;
  for (int b = (int) n_reach - 1; b >= 1; b--) {
    int p = idom[b];
    if (p >= 0) {
      dom_next[b] = dom_head[p];
      dom_head[p] = b;
    }
  }

  /* 4. Dominance frontiers (flat linked edge pool, deduped per target b). */
  int *df_head = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  int *df_mark = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  for (i = 0; i < n_reach; i++) df_head[i] = df_mark[i] = -1;
  size_t df_cap = n_reach * 4 + 16, df_len = 0;
  int *df_to = gen_malloc (gen_ctx, df_cap * sizeof (int));
  int *df_next = gen_malloc (gen_ctx, df_cap * sizeof (int));

  for (size_t b = 1; b < n_reach; b++) {
    if (DLIST_LENGTH (in_edge_t, rpo_bbs[b]->in_edges) < 2) continue;
    /* Synthetic exit_bb (and any empty BB) has no insns and cannot hold phis. */
    if (DLIST_HEAD (bb_insn_t, rpo_bbs[b]->bb_insns) == NULL) continue;
    for (edge_t e = DLIST_HEAD (in_edge_t, rpo_bbs[b]->in_edges); e != NULL;
         e = DLIST_NEXT (in_edge_t, e)) {
      int runner = rpo_of[e->src->index];
      if (runner < 0) continue;
      while (runner >= 0 && runner != idom[b]) {
        if (df_mark[runner] != (int) b) {
          df_mark[runner] = (int) b;
          if (df_len == df_cap) {
            size_t new_cap = df_cap * 2;
            int *nto = gen_malloc (gen_ctx, new_cap * sizeof (int));
            int *nnx = gen_malloc (gen_ctx, new_cap * sizeof (int));
            memcpy (nto, df_to, df_len * sizeof (int));
            memcpy (nnx, df_next, df_len * sizeof (int));
            gen_free (gen_ctx, df_to);
            gen_free (gen_ctx, df_next);
            df_to = nto;
            df_next = nnx;
            df_cap = new_cap;
          }
          df_to[df_len] = (int) b;
          df_next[df_len] = df_head[runner];
          df_head[runner] = (int) df_len;
          df_len++;
        }
        if (runner == 0) break;
        runner = idom[runner];
      }
    }
  }
  gen_profile_mark ("  SSA.dom_and_df", _pt);

  /* 5. Single-pass pruned def/use scan: record per-var def-BBs and upward-exposed
     use-BBs (uses occurring before any def of the var in that BB).  A var can only
     need phis if it has both at least one explicit def and at least one upward-exposed
     use. */
  _pt = real_usec_time ();
  int *def_head = gen_malloc (gen_ctx, n_vars * sizeof (int));
  int *use_head = gen_malloc (gen_ctx, n_vars * sizeof (int));
  int *last_def_bb = gen_malloc (gen_ctx, n_vars * sizeof (int));
  int *last_use_bb = gen_malloc (gen_ctx, n_vars * sizeof (int));
  for (i = 0; i < n_vars; i++) {
    def_head[i] = -1;
    use_head[i] = -1;
    last_def_bb[i] = -1;
    last_use_bb[i] = -1;
  }
  size_t def_cap = n_vars * 2 + 64, def_len = 0;
  int *def_bb_val = gen_malloc (gen_ctx, def_cap * sizeof (int));
  int *def_bb_next = gen_malloc (gen_ctx, def_cap * sizeof (int));
  size_t use_cap = n_vars * 2 + 64, use_len = 0;
  int *use_bb_val = gen_malloc (gen_ctx, use_cap * sizeof (int));
  int *use_bb_next = gen_malloc (gen_ctx, use_cap * sizeof (int));

  for (size_t b = 0; b < n_reach; b++) {
    bb = rpo_bbs[b];
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      if (bb_insn->insn->code == MIR_PHI || bb_insn->insn->code == MIR_LABEL) continue;
      FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
        if (var <= MAX_HARD_REG || var > max_var) continue;
        if (last_def_bb[var] != (int) b && last_use_bb[var] != (int) b) {
          last_use_bb[var] = (int) b;
          if (use_len == use_cap) {
            size_t new_cap = use_cap * 2;
            int *nv = gen_malloc (gen_ctx, new_cap * sizeof (int));
            int *nn = gen_malloc (gen_ctx, new_cap * sizeof (int));
            memcpy (nv, use_bb_val, use_len * sizeof (int));
            memcpy (nn, use_bb_next, use_len * sizeof (int));
            gen_free (gen_ctx, use_bb_val);
            gen_free (gen_ctx, use_bb_next);
            use_bb_val = nv;
            use_bb_next = nn;
            use_cap = new_cap;
          }
          use_bb_val[use_len] = (int) b;
          use_bb_next[use_len] = use_head[var];
          use_head[var] = (int) use_len;
          use_len++;
        }
      }
      FOREACH_OUT_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
        if (var <= MAX_HARD_REG || var > max_var) continue;
        if (last_def_bb[var] != (int) b) {
          last_def_bb[var] = (int) b;
          if (def_len == def_cap) {
            size_t new_cap = def_cap * 2;
            int *nv = gen_malloc (gen_ctx, new_cap * sizeof (int));
            int *nn = gen_malloc (gen_ctx, new_cap * sizeof (int));
            memcpy (nv, def_bb_val, def_len * sizeof (int));
            memcpy (nn, def_bb_next, def_len * sizeof (int));
            gen_free (gen_ctx, def_bb_val);
            gen_free (gen_ctx, def_bb_next);
            def_bb_val = nv;
            def_bb_next = nn;
            def_cap = new_cap;
          }
          def_bb_val[def_len] = (int) b;
          def_bb_next[def_len] = def_head[var];
          def_head[var] = (int) def_len;
          def_len++;
        }
      }
    }
  }
  gen_profile_mark ("  SSA.def_scan", _pt);

  /* 6. Pruned phi insertion: for each var with defs & upward-exposed uses,
     compute exact live-in BBs by sparse backward BFS from its upward-exposed
     uses (stopping at def BBs), then place phis ONLY at DF+(defs(v)) ∩ live_in(v). */
  _pt = real_usec_time ();
  int *has_phi = df_mark; /* reuse */
  int *in_work = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  int *phi_work = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  int *def_stamp = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  int *live_in = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  int *live_q = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (int));
  for (i = 0; i < n_reach; i++)
    has_phi[i] = in_work[i] = def_stamp[i] = live_in[i] = -1;

  for (MIR_reg_t v = MAX_HARD_REG + 1; v <= max_var; v++) {
    if (use_head[v] < 0 || def_head[v] < 0) continue;
    int iv = (int) v;
    size_t wlen = 0, qlen = 0;
    for (int idx = def_head[v]; idx >= 0; idx = def_bb_next[idx]) {
      int db = def_bb_val[idx];
      def_stamp[db] = iv;
      if (in_work[db] != iv) {
        in_work[db] = iv;
        phi_work[wlen++] = db;
      }
    }
    for (int idx = use_head[v]; idx >= 0; idx = use_bb_next[idx]) {
      int ub = use_bb_val[idx];
      if (live_in[ub] != iv) {
        live_in[ub] = iv;
        live_q[qlen++] = ub;
      }
    }
    for (size_t qi = 0; qi < qlen; qi++) {
      int cur = live_q[qi];
      for (edge_t e = DLIST_HEAD (in_edge_t, rpo_bbs[cur]->in_edges); e != NULL;
           e = DLIST_NEXT (in_edge_t, e)) {
        int p = rpo_of[e->src->index];
        if (p < 0 || def_stamp[p] == iv || live_in[p] == iv) continue;
        live_in[p] = iv;
        live_q[qlen++] = p;
      }
    }
    for (size_t wi = 0; wi < wlen; wi++) {
      int d = phi_work[wi];
      for (int e = df_head[d]; e >= 0; e = df_next[e]) {
        int y = df_to[e];
        if (live_in[y] == iv && has_phi[y] != iv) {
          has_phi[y] = iv;
          MIR_op_t op = _MIR_new_var_op (ctx, v);
          bb_insn_t phi = create_phi (gen_ctx, rpo_bbs[y], op);
          for (size_t k = 1; k < phi->insn->nops; k++) phi->insn->ops[k].data = NULL;
          VARR_PUSH (bb_insn_t, phis, phi);
          if (in_work[y] != iv) {
            in_work[y] = iv;
            phi_work[wlen++] = y;
          }
        }
      }
    }
  }
  gen_profile_mark ("  SSA.insert_phis", _pt);
  if (gen_profile_enabled ())
    fprintf (stderr, "  PROF   after insert_phis: phis=%zu rss=%ld KB\n",
             VARR_LENGTH (bb_insn_t, phis), gen_profile_rss_kb ());

  /* 7. Iterative dominator-tree DFS to wire all uses and phi operands in O(N). */
  _pt = real_usec_time ();
  bb_insn_t *cur_def = gen_malloc (gen_ctx, n_vars * sizeof (bb_insn_t));
  memset (cur_def, 0, n_vars * sizeof (bb_insn_t));
  size_t undo_cap = n_vars * 2 + 256, undo_len = 0;
  ssa_undo_el_t *undo_stk = gen_malloc (gen_ctx, undo_cap * sizeof (ssa_undo_el_t));
  ssa_dfs_frame_t *dfs_stk
    = gen_malloc (gen_ctx, (n_reach > 0 ? n_reach : 1) * sizeof (ssa_dfs_frame_t));

  if (n_reach > 0) {
    size_t sp = 0;
    dfs_stk[0].bb_rpo = 0;
    dfs_stk[0].next_child = -2; /* -2 = not yet entered */
    dfs_stk[0].undo_mark = 0;
    sp = 1;

    while (sp > 0) {
      ssa_dfs_frame_t *fr = &dfs_stk[sp - 1];
      if (fr->next_child == -2) {
        int b = fr->bb_rpo;
        bb = rpo_bbs[b];
        fr->undo_mark = undo_len;

        for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
             bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
          if (bb_insn->insn->code == MIR_PHI) {
            MIR_reg_t preg = bb_insn->insn->ops[0].u.var;
            if (undo_len == undo_cap) {
              size_t nc = undo_cap * 2;
              ssa_undo_el_t *nu = gen_malloc (gen_ctx, nc * sizeof (ssa_undo_el_t));
              memcpy (nu, undo_stk, undo_len * sizeof (ssa_undo_el_t));
              gen_free (gen_ctx, undo_stk);
              undo_stk = nu;
              undo_cap = nc;
            }
            undo_stk[undo_len].reg = preg;
            undo_stk[undo_len].prev_def = cur_def[preg];
            undo_len++;
            cur_def[preg] = bb_insn;
          } else {
            insns_num++;
            FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
              gen_assert (var > MAX_HARD_REG);
              bb_insn_t d = cur_def[var];
              if (d == NULL) d = get_fake_insn (gen_ctx, arg_bb_insns, var);
              bb_insn->insn->ops[op_num].data = d;
            }
            FOREACH_OUT_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
              if (undo_len == undo_cap) {
                size_t nc = undo_cap * 2;
                ssa_undo_el_t *nu = gen_malloc (gen_ctx, nc * sizeof (ssa_undo_el_t));
                memcpy (nu, undo_stk, undo_len * sizeof (ssa_undo_el_t));
                gen_free (gen_ctx, undo_stk);
                undo_stk = nu;
                undo_cap = nc;
              }
              undo_stk[undo_len].reg = var;
              undo_stk[undo_len].prev_def = cur_def[var];
              undo_len++;
              cur_def[var] = bb_insn;
            }
          }
        }

        /* Fill phi operands on successor BBs for each outgoing edge from bb. */
        for (edge_t e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL;
             e = DLIST_NEXT (out_edge_t, e)) {
          bb_t succ = e->dst;
          bb_insn_t h = DLIST_HEAD (bb_insn_t, succ->bb_insns);
          if (h != NULL && h->insn->code == MIR_LABEL) h = DLIST_NEXT (bb_insn_t, h);
          if (h == NULL || h->insn->code != MIR_PHI) continue;
          size_t k = 1;
          for (edge_t ie = DLIST_HEAD (in_edge_t, succ->in_edges); ie != NULL;
               ie = DLIST_NEXT (in_edge_t, ie), k++)
            if (ie == e) break;
          for (; h != NULL && h->insn->code == MIR_PHI; h = DLIST_NEXT (bb_insn_t, h)) {
            MIR_reg_t preg = h->insn->ops[0].u.var;
            bb_insn_t d = cur_def[preg];
            if (d == NULL) d = get_fake_insn (gen_ctx, arg_bb_insns, preg);
            h->insn->ops[k].data = d;
          }
        }

        fr->next_child = dom_head[b];
      }

      if (fr->next_child >= 0) {
        int child = fr->next_child;
        fr->next_child = dom_next[child];
        dfs_stk[sp].bb_rpo = child;
        dfs_stk[sp].next_child = -2;
        dfs_stk[sp].undo_mark = 0;
        sp++;
      } else {
        while (undo_len > fr->undo_mark) {
          undo_len--;
          cur_def[undo_stk[undo_len].reg] = undo_stk[undo_len].prev_def;
        }
        sp--;
      }
    }
  }

  /* Any phi operand from an unreachable predecessor becomes undef. */
  for (i = 0; i < VARR_LENGTH (bb_insn_t, phis); i++) {
    bb_insn_t phi = VARR_GET (bb_insn_t, phis, i);
    for (size_t k = 1; k < phi->insn->nops; k++)
      if (phi->insn->ops[k].data == NULL)
        phi->insn->ops[k].data = get_fake_insn (gen_ctx, undef_insns, phi->insn->ops[0].u.var);
  }

  /* Wire any unreachable BBs (e.g. LADDR targets with rpost == 0). */
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    if (rpo_of[bb->index] >= 0) continue;
    size_t mark = undo_len;
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      if (bb_insn->insn->code == MIR_PHI) continue;
      insns_num++;
      FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
        gen_assert (var > MAX_HARD_REG);
        bb_insn_t d = cur_def[var];
        if (d == NULL) d = get_fake_insn (gen_ctx, undef_insns, var);
        bb_insn->insn->ops[op_num].data = d;
      }
      FOREACH_OUT_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
        if (undo_len == undo_cap) {
          size_t nc = undo_cap * 2;
          ssa_undo_el_t *nu = gen_malloc (gen_ctx, nc * sizeof (ssa_undo_el_t));
          memcpy (nu, undo_stk, undo_len * sizeof (ssa_undo_el_t));
          gen_free (gen_ctx, undo_stk);
          undo_stk = nu;
          undo_cap = nc;
        }
        undo_stk[undo_len].reg = var;
        undo_stk[undo_len].prev_def = cur_def[var];
        undo_len++;
        cur_def[var] = bb_insn;
      }
    }
    while (undo_len > mark) {
      undo_len--;
      cur_def[undo_stk[undo_len].reg] = undo_stk[undo_len].prev_def;
    }
  }
  gen_profile_mark ("  SSA.dom_dfs_wire", _pt);

  gen_free (gen_ctx, dfs_stk);
  gen_free (gen_ctx, undo_stk);
  gen_free (gen_ctx, cur_def);
  gen_free (gen_ctx, live_q);
  gen_free (gen_ctx, live_in);
  gen_free (gen_ctx, def_stamp);
  gen_free (gen_ctx, phi_work);
  gen_free (gen_ctx, in_work);
  gen_free (gen_ctx, use_bb_next);
  gen_free (gen_ctx, use_bb_val);
  gen_free (gen_ctx, def_bb_next);
  gen_free (gen_ctx, def_bb_val);
  gen_free (gen_ctx, last_use_bb);
  gen_free (gen_ctx, last_def_bb);
  gen_free (gen_ctx, use_head);
  gen_free (gen_ctx, def_head);
  gen_free (gen_ctx, df_next);
  gen_free (gen_ctx, df_to);
  gen_free (gen_ctx, df_mark);
  gen_free (gen_ctx, df_head);
  gen_free (gen_ctx, dom_next);
  gen_free (gen_ctx, dom_head);
  gen_free (gen_ctx, idom);
  gen_free (gen_ctx, rpo_of);

  /* minimization can not be switched off for def_use representation
     building as it clears ops[0].data: */
  _pt = real_usec_time ();
  minimize_ssa (gen_ctx, insns_num);
  gen_profile_mark ("  SSA.minimize", _pt);
  gen_profile_ir_size (gen_ctx, "ssa.minimize");
  _pt = real_usec_time ();
  make_ssa_def_use_repr (gen_ctx);
  gen_profile_mark ("  SSA.def_use_repr", _pt);
  if (rename_p) {
    VARR_TRUNC (size_t, curr_reg_indexes, 0);
    _pt = real_usec_time ();
    rename_regs (gen_ctx);
    gen_profile_mark ("  SSA.rename_regs", _pt);
    gen_profile_ir_size (gen_ctx, "ssa.rename");
  }
}

static void make_conventional_ssa (gen_ctx_t gen_ctx) { /* requires life info */
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_type_t type;
  MIR_reg_t var, dest_var;
  MIR_insn_code_t move_code;
  MIR_insn_t insn, new_insn;
  bb_t bb, prev_bb;
  bb_insn_t bb_insn, next_bb_insn, tail, new_bb_insn, after;
  edge_t e;
  ssa_edge_t se;

  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
      next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
      if ((insn = bb_insn->insn)->code == MIR_LABEL) continue;
      if (insn->code != MIR_PHI) break;
      gen_assert (insn->ops[0].mode == MIR_OP_VAR && insn->ops[0].u.var > MAX_HARD_REG);
      dest_var = var = insn->ops[0].u.var;
      type = MIR_reg_type (gen_ctx->ctx, var - MAX_HARD_REG, curr_func_item->u.func);
      move_code = get_move_code (type);
      dest_var = get_new_ssa_reg (gen_ctx, var, '%', TRUE);
      gen_assert (dest_var != MIR_NON_VAR);
      e = DLIST_HEAD (in_edge_t, bb->in_edges);
      for (size_t i = 1; i < insn->nops; i++) {
        se = insn->ops[i].data;
        insn->ops[i].data = NULL;
        new_insn = MIR_new_insn (ctx, move_code, _MIR_new_var_op (ctx, dest_var), insn->ops[i]);
        if ((tail = DLIST_TAIL (bb_insn_t, e->src->bb_insns)) == NULL) {
          for (prev_bb = DLIST_PREV (bb_t, e->src), after = NULL;
               prev_bb != NULL && (after = DLIST_TAIL (bb_insn_t, prev_bb->bb_insns)) == NULL;
               prev_bb = DLIST_PREV (bb_t, prev_bb));
          if (after != NULL)
            MIR_insert_insn_after (ctx, curr_func_item, after->insn, new_insn);
          else
            MIR_prepend_insn (ctx, curr_func_item, new_insn);
          new_bb_insn = create_bb_insn (gen_ctx, new_insn, e->src);
          DLIST_APPEND (bb_insn_t, e->src->bb_insns, new_bb_insn);
        } else if (MIR_any_branch_code_p (tail->insn->code)) {
          gen_add_insn_before (gen_ctx, tail->insn, new_insn);
        } else {
          gen_add_insn_after (gen_ctx, tail->insn, new_insn);
        }
        new_insn->ops[1].data = se;
        se->use = new_insn->data;
        se->use_op_num = 1;
        add_ssa_edge (gen_ctx, new_insn->data, 0, bb_insn, (int) i);
        insn->ops[i].mode = MIR_OP_VAR;
        insn->ops[i].u.var = dest_var;
        e = DLIST_NEXT (in_edge_t, e);
      }
      /* Always take the slow path when the phi result has uses (issue #454 /
         MIR #455 follow-up): a same-bb rename is a lost-copy hazard on
         self-loop edges (phi-input mov of dest_var is inserted before the
         tail branch).  When there are no uses, leave the phi as dest_var. */
      if (insn->ops[0].data != NULL) {
        new_insn = MIR_new_insn (ctx, move_code, _MIR_new_var_op (ctx, var),
                                 _MIR_new_var_op (ctx, dest_var));
        gen_add_insn_after (gen_ctx, insn, new_insn);
        new_insn->ops[0].data = insn->ops[0].data;
        insn->ops[0] = new_insn->ops[1];
        change_ssa_edge_list_def (new_insn->ops[0].data, new_insn->data, 0, MIR_NON_VAR,
                                  MIR_NON_VAR);
        add_ssa_edge (gen_ctx, bb_insn, 0, new_insn->data, 1);
      }
    }
}

static void free_fake_bb_insns (gen_ctx_t gen_ctx, VARR (bb_insn_t) * bb_insns) {
  bb_insn_t bb_insn;

  while (VARR_LENGTH (bb_insn_t, bb_insns) != 0)
    if ((bb_insn = VARR_POP (bb_insn_t, bb_insns)) != NULL) {  // ??? specialized free funcs
      remove_insn_ssa_edges (gen_ctx, bb_insn->insn);
      gen_free (gen_ctx, bb_insn->insn); /* we can not use gen_delete as the insn not in the list */
      gen_free (gen_ctx, bb_insn);
    }
}

static void undo_build_ssa (gen_ctx_t gen_ctx) {
  bb_t bb;
  bb_insn_t bb_insn, next_bb_insn;
  ssa_edge_t se, next_se;
  int op_num;
  MIR_reg_t var;
  MIR_insn_t insn;
  insn_var_iterator_t iter;

  free_fake_bb_insns (gen_ctx, arg_bb_insns);
  free_fake_bb_insns (gen_ctx, undef_insns);
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      insn = bb_insn->insn;
      FOREACH_OUT_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
        /* all sse after ssa combine available only from defs */
        for (se = insn->ops[op_num].data; se != NULL; se = next_se) {
          next_se = se->next_use;
          free_ssa_edge (gen_ctx, se);
        }
      }
      for (size_t i = 0; i < insn->nops; i++) insn->ops[i].data = NULL;
    }
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
      next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
      if (bb_insn->insn->code == MIR_PHI) gen_delete_insn (gen_ctx, bb_insn->insn);
    }
}

static void init_ssa (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  gen_ctx->ssa_ctx = gen_malloc (gen_ctx, sizeof (struct ssa_ctx));
  VARR_CREATE (bb_insn_t, arg_bb_insns, alloc, 0);
  VARR_CREATE (bb_insn_t, undef_insns, alloc, 0);
  VARR_CREATE (bb_insn_t, phis, alloc, 0);
  VARR_CREATE (bb_insn_t, deleted_phis, alloc, 0);
  HTAB_CREATE (def_tab_el_t, def_tab, alloc, 1024, def_tab_el_hash, def_tab_el_eq, gen_ctx);
  non_local_regs = bitmap_create2 (alloc, 1024);
  VARR_CREATE (ssa_edge_t, ssa_edges_to_process, alloc, 512);
  VARR_CREATE (size_t, curr_reg_indexes, alloc, 4096);
  VARR_CREATE (char, reg_name, alloc, 20);
}

static void finish_ssa (gen_ctx_t gen_ctx) {
  VARR_DESTROY (bb_insn_t, arg_bb_insns);
  VARR_DESTROY (bb_insn_t, undef_insns);
  VARR_DESTROY (bb_insn_t, phis);
  VARR_DESTROY (bb_insn_t, deleted_phis);
  HTAB_DESTROY (def_tab_el_t, def_tab);
  bitmap_destroy (non_local_regs);
  VARR_DESTROY (ssa_edge_t, ssa_edges_to_process);
  VARR_DESTROY (size_t, curr_reg_indexes);
  VARR_DESTROY (char, reg_name);
  gen_free (gen_ctx, gen_ctx->ssa_ctx);
  gen_ctx->ssa_ctx = NULL;
}

/* New Page */

/* If we have addr insns we transforming addressable pseudos to memory if the addr insn can not be
   elimnated and memory of addressable pseudos to pseudos otherwise.  */

/* Add all copies which are uses of bb_insn to temp_bb_insns2.  Return TRUE if all bb_insn uses
   (skipping moves) are memory address.  Collect insns which bb_insn uses are memory in
   bb_mem_insns. */
/* Can a memory access of TYPE through the address of a register of REG_TYPE
   become an access of the register itself?  The rewrite replaces m[a] with
   the register (an extension for a narrower integer), so the access must be
   at the register's start, and of the register's class: an integer register
   read or written as an integer, a float register only as its own type.
   Otherwise (a float read through a uint32_t *, as in libvorbis' unitnorm)
   the result is an integer insn on a float register, which no target can
   encode, so the variable stays in memory.  */
static int addr_mem_access_ok_p (MIR_type_t reg_type, MIR_op_t *mem_op) {
  MIR_type_t type = mem_op->u.var_mem.type;

  if (mem_op->u.var_mem.disp != 0 || mem_op->u.var_mem.index != MIR_NON_VAR) return FALSE;
  if (reg_type == MIR_T_F || reg_type == MIR_T_D || reg_type == MIR_T_LD) return type == reg_type;
  return MIR_int_type_p (type) || type == MIR_T_P;
}

static int ssa_op_zero_p (MIR_op_t op) {
  if (op.mode == MIR_OP_VAR && op.data != NULL) {
    ssa_edge_t se = op.data;
    MIR_insn_t def = se->def->insn;
    if (def->code == MIR_MOV && def->nops >= 2) op = def->ops[1];
  }
  return (op.mode == MIR_OP_INT && op.u.i == 0) || (op.mode == MIR_OP_UINT && op.u.u == 0);
}

static int addr_null_cmp_p (MIR_insn_t insn, int use_op_num) {
  if ((insn->code != MIR_BEQ && insn->code != MIR_BNE) || insn->nops < 3) return FALSE;
  if (use_op_num != 1 && use_op_num != 2) return FALSE;
  return ssa_op_zero_p (insn->ops[3 - use_op_num]);
}

static int collect_addr_uses (gen_ctx_t gen_ctx, bb_insn_t bb_insn,
                              VARR (bb_insn_t) * bb_mem_insns, MIR_type_t reg_type) {
  int res = TRUE;

  gen_assert (MIR_addr_code_p (bb_insn->insn->code) || move_p (bb_insn->insn));
  for (ssa_edge_t se = bb_insn->insn->ops[0].data; se != NULL; se = se->next_use) {
    if (se->use->insn->ops[se->use_op_num].mode == MIR_OP_VAR_MEM) {
      /* Address used as a memory base/index.  Only pure moves of that mem
         are tracked for elimination; CALL/aggregate ops with VAR_MEM (e.g.
         nested by-value List/Map block moves) mean the addr is not
         eliminable — return FALSE rather than asserting. */
      if (!move_code_p (se->use->insn->code) || se->use_op_num > 1
          || !addr_mem_access_ok_p (reg_type, &se->use->insn->ops[se->use_op_num])) {
        res = FALSE;
        continue;
      }
      if (bb_mem_insns != NULL) VARR_PUSH (bb_insn_t, bb_mem_insns, se->use);
      continue;
    }
    if (addr_null_cmp_p (se->use->insn, se->use_op_num)) {
      /* An address of a local pseudo is guaranteed non-null; keep it
         eliminable so &local passed to an inlined null-guarded helper
         (e.g. sqlite3Utf8Read(..., &zPattern)) still promotes to a register. */
      if (bb_mem_insns != NULL) VARR_PUSH (bb_insn_t, bb_mem_insns, se->use);
      continue;
    }
    if (!move_p (se->use->insn)) {
      res = FALSE;
    } else if (bitmap_set_bit_p (temp_bitmap2, se->use->index)) {
      VARR_PUSH (bb_insn_t, temp_bb_insns2, se->use);
    }
  }
  return res;
}

/* Return TRUE if all addr insn (bb_insn) uses (skipping moves) are memory address.
   Collect insns which addr uses are memory in bb_mem_insns. */
static int addr_eliminable_p (gen_ctx_t gen_ctx, bb_insn_t bb_insn,
                              VARR (bb_insn_t) * bb_mem_insns) {
  int res = TRUE;
  MIR_reg_t var = bb_insn->insn->ops[1].u.var;
  MIR_type_t reg_type
    = var <= MAX_HARD_REG ? MIR_T_I64
                          : MIR_reg_type (gen_ctx->ctx, var - MAX_HARD_REG, curr_func_item->u.func);

  bitmap_clear (temp_bitmap2);
  VARR_TRUNC (bb_insn_t, temp_bb_insns2, 0);
  if (bb_mem_insns != NULL) VARR_TRUNC (bb_insn_t, bb_mem_insns, 0);
  if (!collect_addr_uses (gen_ctx, bb_insn, bb_mem_insns, reg_type)) res = FALSE;
  while (VARR_LENGTH (bb_insn_t, temp_bb_insns2) != 0) {
    bb_insn_t copy_bb_insn = VARR_POP (bb_insn_t, temp_bb_insns2);
    if (!collect_addr_uses (gen_ctx, copy_bb_insn, bb_mem_insns, reg_type)) res = FALSE;
  }
  return res;
}

// aliasing, loc ???
static void transform_addrs (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  int op_num, out_p, ssa_rebuild_p = FALSE;
  MIR_type_t type;
  MIR_insn_code_t move_code;
  MIR_reg_t var, reg, addr_reg, new_reg;
  MIR_insn_t insn, addr_insn, new_insn;
  bb_insn_t bb_insn, next_bb_insn;
  ssa_edge_t se;
  MIR_func_t func = curr_func_item->u.func;

  gen_assert (addr_insn_p);
  bitmap_clear (addr_regs);
  VARR_TRUNC (bb_insn_t, temp_bb_insns, 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
      if (MIR_addr_code_p (bb_insn->insn->code)) {
        VARR_PUSH (bb_insn_t, temp_bb_insns, bb_insn);
      } else if (move_p (bb_insn->insn)) {
        gen_assert (bb_insn->insn->ops[1].data != NULL);
      }
  if (VARR_LENGTH (bb_insn_t, temp_bb_insns) == 0)
    return; /* all addr insns can be unreachable and removed */
  for (size_t i = 0; i < VARR_LENGTH (bb_insn_t, temp_bb_insns); i++) {
    bb_insn = VARR_GET (bb_insn_t, temp_bb_insns, i);
    insn = bb_insn->insn;
    gen_assert (MIR_addr_code_p (insn->code) && insn->ops[0].mode == MIR_OP_VAR
                && insn->ops[1].mode == MIR_OP_VAR);
    if (!addr_eliminable_p (gen_ctx, bb_insn, NULL))
      bitmap_set_bit_p (addr_regs, insn->ops[1].u.var);
  }
  addr_insn = NULL;       /* to remove warning */
  addr_reg = MIR_NON_VAR; /* to remove warning */
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
      insn = bb_insn->insn;
      next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
      if (insn->code == MIR_PHI) {
        /* we keep conventional SSA -- do nothing when we keep pseudo */
        if (!bitmap_bit_p (addr_regs, insn->ops[0].u.var)) continue;
        DEBUG (2, {
          fprintf (debug_file, "  deleting phi for pseudo transformed into memory ");
          print_bb_insn (gen_ctx, insn->data, TRUE);
        });
        ssa_delete_insn (gen_ctx, insn);
      } else if (insn->code == MIR_USE) {
        int change_p = FALSE;
        /* we keep conventional SSA -- do nothing */
        for (size_t i = 0; i < insn->nops; i++) {
          gen_assert (insn->ops[i].mode == MIR_OP_VAR);
          if (!bitmap_bit_p (addr_regs, insn->ops[i].u.var)) continue;
          remove_ssa_edge (gen_ctx, insn->ops[i].data);
          for (size_t j = i; j + 1 < insn->nops; j++) insn->ops[j] = insn->ops[j + 1];
          change_p = TRUE;
          i--;
          insn->nops--;
        }
        if (change_p) {
          DEBUG (2, {
            fprintf (debug_file, "  modifying use to ");
            print_bb_insn (gen_ctx, insn->data, TRUE);
          });
        }
      } else if (!MIR_addr_code_p (insn->code)) { /* change reg to memory */
        MIR_reg_t prev_reg = 0;
        for (op_num = 0; op_num < (int) insn->nops; op_num++) {
          if (insn->ops[op_num].mode == MIR_OP_VAR) {
            var = insn->ops[op_num].u.var;
            MIR_insn_op_mode (gen_ctx->ctx, insn, op_num, &out_p);
          } else if (insn->ops[op_num].mode == MIR_OP_VAR_MEM) {
            var = insn->ops[op_num].u.var_mem.base;
            if (var == MIR_NON_VAR) continue;
            out_p = FALSE;
          } else {
            continue;
          }
          if (var <= MAX_HARD_REG) continue;
          reg = var;
          if (!bitmap_bit_p (addr_regs, reg)) continue;
          DEBUG (2, {
            fprintf (debug_file, "  ");
            print_bb_insn (gen_ctx, bb_insn, TRUE);
          });
          if (reg != prev_reg) {
            addr_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
            addr_insn = MIR_new_insn (ctx, MIR_ADDR, _MIR_new_var_op (ctx, addr_reg),
                                      _MIR_new_var_op (ctx, reg));
            gen_add_insn_before (gen_ctx, insn, addr_insn);
            prev_reg = reg;
            DEBUG (2, {
              fprintf (debug_file, "    adding before: ");
              print_bb_insn (gen_ctx, addr_insn->data, TRUE);
            });
          }
          type = MIR_reg_type (ctx, reg - MAX_HARD_REG, func);
          move_code = get_move_code (type);
          new_reg = gen_new_temp_reg (gen_ctx, type, func);
          if (out_p) { /* p = ... => addr t2, p (no edge for p); t = ...; mem[t2] = t */
            new_insn = MIR_new_insn (ctx, move_code,
                                     _MIR_new_var_mem_op (ctx, type, 0, addr_reg, MIR_NON_VAR, 0),
                                     _MIR_new_var_op (ctx, new_reg));
            gen_add_insn_after (gen_ctx, insn, new_insn);
            gen_assert (insn->ops[op_num].mode == MIR_OP_VAR);
            insn->ops[op_num].u.var = new_reg;
            while ((se = insn->ops[op_num].data) != NULL) remove_ssa_edge (gen_ctx, se);
            if (!ssa_rebuild_p) {
              add_ssa_edge (gen_ctx, addr_insn->data, 0, new_insn->data, 0);
              add_ssa_edge (gen_ctx, bb_insn, op_num, new_insn->data, 1);
            }
          } else { /* ... = p => addr t2, p (no edge for p); t = mem[t2]; ... = t */
            new_insn = MIR_new_insn (ctx, move_code, _MIR_new_var_op (ctx, new_reg),
                                     _MIR_new_var_mem_op (ctx, type, 0, addr_reg, MIR_NON_VAR, 0));
            gen_add_insn_before (gen_ctx, insn, new_insn);
            if (insn->ops[op_num].mode == MIR_OP_VAR) {
              insn->ops[op_num].u.var = new_reg;
            } else {
              gen_assert (insn->ops[op_num].mode == MIR_OP_VAR_MEM
                          && insn->ops[op_num].u.var_mem.base == reg);
              insn->ops[op_num].u.var_mem.base = new_reg;
            }
            if (insn->ops[op_num].data != NULL) remove_ssa_edge (gen_ctx, insn->ops[op_num].data);
            if (!ssa_rebuild_p) {
              add_ssa_edge (gen_ctx, addr_insn->data, 0, new_insn->data, 1);
              add_ssa_edge (gen_ctx, new_insn->data, 0, bb_insn, op_num);
            }
          }
          DEBUG (2, {
            fprintf (debug_file, "    adding %s: ", out_p ? "after" : "before");
            print_bb_insn (gen_ctx, new_insn->data, TRUE);
            fprintf (debug_file, "    changing to ");
            print_bb_insn (gen_ctx, bb_insn, TRUE);
          });
        }
      } else if (!bitmap_bit_p (addr_regs, insn->ops[1].u.var)) {
        /* addr a, p: change reg mem to reg */
        MIR_UNUSED int res = addr_eliminable_p (gen_ctx, bb_insn, temp_bb_insns);
        se = insn->ops[1].data;
        gen_assert (res);
        while (VARR_LENGTH (bb_insn_t, temp_bb_insns) != 0) {
          /* ... = m[a] => ... = p; m[a] = ... => p = ... */
          bb_insn_t use_bb_insn = VARR_POP (bb_insn_t, temp_bb_insns);
          MIR_insn_t use_insn = use_bb_insn->insn;
          if (use_insn->code == MIR_BEQ || use_insn->code == MIR_BNE) {
            /* Replace non-null &local operand in null-check branch with a
               temp reg holding 1 (valid simplified MIR) so GVN folds the
               branch away cleanly on the next pass. */
            op_num = ssa_op_zero_p (use_insn->ops[2]) ? 1 : 2;
            new_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
            new_insn = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, new_reg),
                                     MIR_new_int_op (ctx, 1));
            gen_add_insn_before (gen_ctx, use_insn, new_insn);
            if (use_insn->ops[op_num].data != NULL)
              remove_ssa_edge (gen_ctx, use_insn->ops[op_num].data);
            use_insn->ops[op_num] = _MIR_new_var_op (ctx, new_reg);
            use_insn->ops[op_num].data = NULL;
            ssa_rebuild_p = TRUE;
            continue;
          }
          gen_assert (move_code_p (use_insn->code));
          op_num = use_insn->ops[0].mode == MIR_OP_VAR_MEM ? 0 : 1;
          ssa_rebuild_p = TRUE;
          switch (use_insn->ops[op_num].u.var_mem.type) {
          case MIR_T_I8: use_insn->code = MIR_EXT8; break;
          case MIR_T_U8: use_insn->code = MIR_UEXT8; break;
          case MIR_T_I16: use_insn->code = MIR_EXT16; break;
          case MIR_T_U16: use_insn->code = MIR_UEXT16; break;
          case MIR_T_I32: use_insn->code = MIR_EXT32; break;
          case MIR_T_U32: use_insn->code = MIR_UEXT32; break;
          default: break;
          }
          if (use_insn->ops[op_num].data != NULL)
            remove_ssa_edge (gen_ctx, use_insn->ops[op_num].data);
          use_insn->ops[op_num].mode = MIR_OP_VAR;
          use_insn->ops[op_num].u.var = insn->ops[1].u.var;
          if (!ssa_rebuild_p) add_ssa_edge (gen_ctx, se->def, se->def_op_num, use_bb_insn, op_num);
        }
        DEBUG (2, {
          fprintf (debug_file, "  deleting ");
          print_bb_insn (gen_ctx, insn->data, TRUE);
        });
        ssa_delete_insn (gen_ctx, insn);
      }
    }
}

/* New Page */

/* Copy propagation */

static int64_t gen_int_log2 (int64_t i) {
  int64_t n;

  if (i <= 0) return -1;
  for (n = 0; (i & 1) == 0; n++, i >>= 1);
  return i == 1 ? n : -1;
}

static int power2_int_op (ssa_edge_t se, MIR_op_t **op_ref) {
  MIR_op_t *op;

  *op_ref = NULL;
  if (se->def->insn->code != MIR_MOV) return -1;
  *op_ref = op = &se->def->insn->ops[1];
  if (op->mode != MIR_OP_INT && op->mode != MIR_OP_UINT) return -1;
  return (int) gen_int_log2 (op->u.i);
}

static int mov_int_op (ssa_edge_t se, int64_t *c) {
  MIR_op_t *op;

  if (se == NULL || se->def->insn->code != MIR_MOV) return FALSE;
  op = &se->def->insn->ops[1];
  if (op->mode != MIR_OP_INT && op->mode != MIR_OP_UINT) return FALSE;
  *c = op->u.i;
  return TRUE;
}

static MIR_insn_t transform_mul_div (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t new_insns[7];
  MIR_op_t temp[6], *op_ref;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_code_t new_code;
  int sh;
  ssa_edge_t se;
  int n;

  switch (insn->code) {
  case MIR_MUL: new_code = MIR_LSH; break;
  case MIR_MULS: new_code = MIR_LSHS; break;
  case MIR_UDIV: new_code = MIR_URSH; break;
  case MIR_UDIVS: new_code = MIR_URSHS; break;
  case MIR_DIV: new_code = MIR_RSH; break;
  case MIR_DIVS: new_code = MIR_RSHS; break;
  default: return insn;
  }
  sh = power2_int_op (insn->ops[2].data, &op_ref);
  if (sh < 0 && (insn->code == MIR_MUL || insn->code == MIR_MULS)
      && (sh = power2_int_op (insn->ops[1].data, &op_ref)) >= 0) {
    temp[0] = insn->ops[1];
    insn->ops[1] = insn->ops[2];
    insn->ops[2] = temp[0];
    ((ssa_edge_t) insn->ops[1].data)->use_op_num = 1;
    ((ssa_edge_t) insn->ops[2].data)->use_op_num = 2;
  }
  if (sh < 0) return insn;
  if (sh == 0) {
    new_insns[0] = MIR_new_insn (ctx, MIR_MOV, insn->ops[0], insn->ops[1]);
    new_insns[0]->ops[1].data = NULL;
    gen_add_insn_before (gen_ctx, insn, new_insns[0]);
    redirect_def (gen_ctx, insn, new_insns[0], FALSE);
    se = insn->ops[1].data;
    add_ssa_edge (gen_ctx, se->def, se->def_op_num, new_insns[0]->data, 1);
    n = 1;
  } else if (insn->code != MIR_DIV && insn->code != MIR_DIVS) {
    temp[0] = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
    new_insns[0] = MIR_new_insn (ctx, MIR_MOV, temp[0], MIR_new_int_op (ctx, sh));
    gen_add_insn_before (gen_ctx, insn, new_insns[0]);
    new_insns[1] = MIR_new_insn (ctx, new_code, insn->ops[0], insn->ops[1], temp[0]);
    new_insns[1]->ops[1].data = NULL;
    gen_add_insn_before (gen_ctx, insn, new_insns[1]);
    redirect_def (gen_ctx, insn, new_insns[1], FALSE);
    se = insn->ops[1].data;
    add_ssa_edge (gen_ctx, se->def, se->def_op_num, new_insns[1]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[0]->data, 0, new_insns[1]->data, 2);
    n = 2;
  } else {
    for (int i = 0; i < 6; i++)
      temp[i] = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
    if (insn->code == MIR_DIV) {
      new_insns[0] = MIR_new_insn (ctx, MIR_MOV, temp[0], MIR_new_int_op (ctx, 63));
      new_insns[1] = MIR_new_insn (ctx, MIR_RSH, temp[1], insn->ops[1], temp[0]);
      new_insns[2] = MIR_new_insn (ctx, MIR_MOV, temp[2], MIR_new_int_op (ctx, op_ref->u.i - 1));
      new_insns[3] = MIR_new_insn (ctx, MIR_AND, temp[3], temp[1], temp[2]);
      new_insns[4] = MIR_new_insn (ctx, MIR_ADD, temp[4], temp[3], insn->ops[1]);
    } else {
      new_insns[0] = MIR_new_insn (ctx, MIR_MOV, temp[0], MIR_new_int_op (ctx, 31));
      new_insns[1] = MIR_new_insn (ctx, MIR_RSHS, temp[1], insn->ops[1], temp[0]);
      new_insns[2] = MIR_new_insn (ctx, MIR_MOV, temp[2], MIR_new_int_op (ctx, op_ref->u.i - 1));
      new_insns[3] = MIR_new_insn (ctx, MIR_ANDS, temp[3], temp[1], temp[2]);
      new_insns[4] = MIR_new_insn (ctx, MIR_ADDS, temp[4], temp[3], insn->ops[1]);
    }
    new_insns[1]->ops[1].data = NULL;
    new_insns[4]->ops[2].data = NULL;
    new_insns[5] = MIR_new_insn (ctx, MIR_MOV, temp[5], MIR_new_int_op (ctx, sh));
    new_insns[6] = MIR_new_insn (ctx, new_code, insn->ops[0], temp[4], temp[5]);
    for (int i = 0; i < 7; i++) gen_add_insn_before (gen_ctx, insn, new_insns[i]);
    add_ssa_edge (gen_ctx, new_insns[0]->data, 0, new_insns[1]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[1]->data, 0, new_insns[3]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[3]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[3]->data, 0, new_insns[4]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[4]->data, 0, new_insns[6]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[5]->data, 0, new_insns[6]->data, 2);
    se = insn->ops[1].data;
    add_ssa_edge (gen_ctx, se->def, se->def_op_num, new_insns[1]->data, 1);
    add_ssa_edge (gen_ctx, se->def, se->def_op_num, new_insns[4]->data, 2);
    redirect_def (gen_ctx, insn, new_insns[6], FALSE);
    n = 7;
  }
  DEBUG (2, {
    for (int i = 0; i < n; i++) {
      fprintf (debug_file, i == 0 ? "      adding " : "        and ");
      print_bb_insn (gen_ctx, new_insns[i]->data, TRUE);
    }
    fprintf (debug_file, "        and deleting ");
    print_bb_insn (gen_ctx, insn->data, TRUE);
  });
  ssa_delete_insn (gen_ctx, insn);
  return new_insns[n - 1];
}

/* dest = src * C when C = (2^m ± 1) << k: shift/mul, add/sub, optional shift.
   Trailing *{2,4,8} is what ssa_combine folds into x86 scale, so i*56 / i*24
   become lea/sub + mem[base,t,8] instead of imul $imm.  *2/*4/*8 is kept as
   MUL (not LSH) so the x86 matcher can emit lea dest,(,src,scale). */
static MIR_insn_code_t mul_scale_code (int muls_p, int sh, int64_t *imm) {
  if (sh >= 1 && sh <= 3) {
    *imm = (int64_t) 1 << sh;
    return muls_p ? MIR_MULS : MIR_MUL;
  }
  *imm = sh;
  return muls_p ? MIR_LSHS : MIR_LSH;
}

static MIR_insn_t transform_mul_imm (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t new_insns[5];
  MIR_op_t src_op, dest_op, t_sh, t_odd, t_mid, tmp;
  MIR_insn_code_t scale_m, scale_k, add_code;
  ssa_edge_t se_src;
  int64_t c, odd, imm_m, imm_k;
  int n, m, k, add_p, max_sh, sh, muls_p;

  if (insn->code != MIR_MUL && insn->code != MIR_MULS) return insn;
  if (insn->ops[0].mode != MIR_OP_VAR || insn->ops[1].mode != MIR_OP_VAR
      || insn->ops[2].mode != MIR_OP_VAR)
    return insn;
  if (!mov_int_op (insn->ops[2].data, &c)) {
    if (!mov_int_op (insn->ops[1].data, &c)) return insn;
    tmp = insn->ops[1];
    insn->ops[1] = insn->ops[2];
    insn->ops[2] = tmp;
    ((ssa_edge_t) insn->ops[1].data)->use_op_num = 1;
    ((ssa_edge_t) insn->ops[2].data)->use_op_num = 2;
  }
  if (c <= 1) return insn;
  odd = c;
  for (k = 0; (odd & 1) == 0; k++, odd >>= 1);
  if (odd <= 1) return insn; /* leftover power of two: transform_mul_div's job */
  add_p = FALSE;
  m = 0;
  if ((sh = (int) gen_int_log2 (odd - 1)) > 0) {
    m = sh;
    add_p = TRUE;
  } else if ((sh = (int) gen_int_log2 (odd + 1)) > 0) {
    m = sh;
  } else {
    return insn;
  }
  muls_p = insn->code == MIR_MULS;
  max_sh = muls_p ? 31 : 63;
  if (m >= max_sh || k >= max_sh) return insn;
  scale_m = mul_scale_code (muls_p, m, &imm_m);
  scale_k = mul_scale_code (muls_p, k, &imm_k);
  add_code = add_p ? (muls_p ? MIR_ADDS : MIR_ADD) : (muls_p ? MIR_SUBS : MIR_SUB);
  se_src = insn->ops[1].data;
  if (se_src == NULL) return insn;
  src_op = insn->ops[1];
  src_op.data = NULL;
  dest_op = insn->ops[0];
  t_sh = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
  t_odd = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
  n = 0;
  new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, t_sh, MIR_new_int_op (ctx, imm_m));
  new_insns[n++] = MIR_new_insn (ctx, scale_m, t_odd, src_op, t_sh);
  if (k == 0) {
    new_insns[n] = MIR_new_insn (ctx, add_code, dest_op, t_odd, src_op);
    new_insns[n]->ops[1].data = new_insns[n]->ops[2].data = NULL;
    n++;
  } else {
    t_mid = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
    new_insns[n] = MIR_new_insn (ctx, add_code, t_mid, t_odd, src_op);
    new_insns[n]->ops[2].data = NULL;
    n++;
    t_sh = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, t_sh, MIR_new_int_op (ctx, imm_k));
    new_insns[n++] = MIR_new_insn (ctx, scale_k, dest_op, t_mid, t_sh);
  }
  for (int i = 0; i < n; i++) gen_add_insn_before (gen_ctx, insn, new_insns[i]);
  add_ssa_edge (gen_ctx, se_src->def, se_src->def_op_num, new_insns[1]->data, 1);
  add_ssa_edge (gen_ctx, new_insns[0]->data, 0, new_insns[1]->data, 2);
  add_ssa_edge (gen_ctx, new_insns[1]->data, 0, new_insns[2]->data, 1);
  add_ssa_edge (gen_ctx, se_src->def, se_src->def_op_num, new_insns[2]->data, 2);
  if (k != 0) {
    add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[4]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[3]->data, 0, new_insns[4]->data, 2);
  }
  redirect_def (gen_ctx, insn, new_insns[n - 1], FALSE);
  DEBUG (2, {
    for (int i = 0; i < n; i++) {
      fprintf (debug_file, i == 0 ? "      adding " : "        and ");
      print_bb_insn (gen_ctx, new_insns[i]->data, TRUE);
    }
    fprintf (debug_file, "        and deleting ");
    print_bb_insn (gen_ctx, insn->data, TRUE);
  });
  ssa_delete_insn (gen_ctx, insn);
  return new_insns[n - 1];
}

static MIR_insn_t replace_bin_with_mov (gen_ctx_t gen_ctx, MIR_insn_t insn, int src_op_num) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t mov;
  ssa_edge_t se = insn->ops[src_op_num].data;

  mov = MIR_new_insn (ctx, MIR_MOV, insn->ops[0], insn->ops[src_op_num]);
  mov->ops[1].data = NULL;
  gen_add_insn_before (gen_ctx, insn, mov);
  redirect_def (gen_ctx, insn, mov, FALSE);
  if (se != NULL) add_ssa_edge (gen_ctx, se->def, se->def_op_num, mov->data, 1);
  DEBUG (2, {
    fprintf (debug_file, "      adding ");
    print_bb_insn (gen_ctx, mov->data, TRUE);
    fprintf (debug_file, "        and deleting ");
    print_bb_insn (gen_ctx, insn->data, TRUE);
  });
  ssa_delete_insn (gen_ctx, insn);
  return mov;
}

/* x±0, x|0, x^0, x&-1 → copy.  Kills the VdbeExec dispatch `sub $0,%ecx`. */
static MIR_insn_t transform_ident_imm (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_op_t tmp;
  int64_t c;
  MIR_insn_code_t code = insn->code;
  int comm_p = FALSE, src;

  /* Opcode first: ops[2] does not exist on a two-operand insn. */
  switch (code) {
  case MIR_ADD:
  case MIR_ADDS:
  case MIR_OR:
  case MIR_ORS:
  case MIR_XOR:
  case MIR_XORS:
  case MIR_AND:
  case MIR_ANDS: comm_p = TRUE; break;
  case MIR_SUB:
  case MIR_SUBS: break;
  default: return insn;
  }
  if (insn->ops[0].mode != MIR_OP_VAR || insn->ops[1].mode != MIR_OP_VAR
      || insn->ops[2].mode != MIR_OP_VAR)
    return insn;
  if (!mov_int_op (insn->ops[2].data, &c)) {
    if (!comm_p || !mov_int_op (insn->ops[1].data, &c)) return insn;
    tmp = insn->ops[1];
    insn->ops[1] = insn->ops[2];
    insn->ops[2] = tmp;
    ((ssa_edge_t) insn->ops[1].data)->use_op_num = 1;
    ((ssa_edge_t) insn->ops[2].data)->use_op_num = 2;
  }
  src = 1;
  if (code == MIR_AND) {
    if (c != -1) return insn; /* 64-bit: only ~0LL is identity; 0xffffffff clears the high half */
  } else if (code == MIR_ANDS) {
    if ((int32_t) c != -1) return insn;
  } else if (c != 0) {
    return insn;
  }
  return replace_bin_with_mov (gen_ctx, insn, src);
}

static int ceil_log2_u32 (uint32_t x) {
  int n = 0;

  if (x <= 1) return 0;
  x--;
  while (x) {
    x >>= 1;
    n++;
  }
  return n;
}

/* Unsigned 32-bit n/d = ((uint64_t) n * magic) >> shift, d not a power of 2. */
static int udiv32_params (uint32_t d, uint32_t *magic, int *shift) {
  int l, s;
  uint64_t m, two_s;

  if (d <= 1) return FALSE;
  l = ceil_log2_u32 (d);
  s = 32 + l - 1;
  if (s <= 0 || s >= 64) return FALSE;
  two_s = (uint64_t) 1 << s;
  m = (two_s + (uint64_t) d - 1) / d;
  if (m == 0 || m > 0xffffffffULL) return FALSE;
  *magic = (uint32_t) m;
  *shift = s;
  return TRUE;
}

/* 32-bit const div: UDIVS via mul+shift; DIVS via branchless abs, unsigned
   div, restore sign.  64-bit DIV/UDIV is transform_div64_imm (umulh magic). */
static MIR_insn_t transform_div_imm (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t new_insns[16];
  MIR_op_t src_op, dest_op, t[10], sh_op, mag_op;
  ssa_edge_t se_src;
  int64_t c;
  uint32_t magic;
  int n, sh, i, signed_p, dneg;
  uint32_t du;

  if (insn->code != MIR_UDIVS && insn->code != MIR_DIVS) return insn;
  if (insn->ops[0].mode != MIR_OP_VAR || insn->ops[1].mode != MIR_OP_VAR
      || insn->ops[2].mode != MIR_OP_VAR)
    return insn;
  if (!mov_int_op (insn->ops[2].data, &c)) return insn;
  signed_p = insn->code == MIR_DIVS;
  dneg = 0;
  if (signed_p) {
    if (c == (int64_t) (int32_t) 0x80000000 || c == 0 || c == 1 || c == -1) return insn;
    if (c < 0) {
      dneg = 1;
      c = -c;
    }
    if (c > 0xffffffffLL) return insn;
    du = (uint32_t) c;
  } else {
    if (c <= 1) return insn;
    du = (uint32_t) c;
  }
  if ((du & (du - 1)) == 0) return insn; /* power of two: transform_mul_div */
  if (!udiv32_params (du, &magic, &sh)) return insn;
  se_src = insn->ops[1].data;
  if (se_src == NULL) return insn;
  src_op = insn->ops[1];
  src_op.data = NULL;
  dest_op = insn->ops[0];
  for (i = 0; i < 8; i++) t[i] = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
  mag_op = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
  sh_op = _MIR_new_var_op (ctx, gen_new_temp_reg (gen_ctx, MIR_T_I64, func));
  n = 0;
  if (signed_p) {
    /* n64=sext(src); sign=n64>>63; abs=(n64^sign)-sign; qpos=abs/d;
       signed_q=(qpos^sign)-sign; dest = d<0 ? -signed_q : signed_q. */
    new_insns[n++] = MIR_new_insn (ctx, MIR_EXT32, t[0], src_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, t[1], MIR_new_int_op (ctx, 63));
    new_insns[n++] = MIR_new_insn (ctx, MIR_RSH, t[2], t[0], t[1]);
    new_insns[n++] = MIR_new_insn (ctx, MIR_XOR, t[3], t[0], t[2]);
    new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, t[4], t[3], t[2]);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, mag_op, MIR_new_int_op (ctx, (int64_t) magic));
    new_insns[n++] = MIR_new_insn (ctx, MIR_MUL, t[5], t[4], mag_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, sh_op, MIR_new_int_op (ctx, sh));
    new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, t[6], t[5], sh_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_XOR, t[7], t[6], t[2]);
    if (dneg)
      new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, dest_op, t[2], t[7]);
    else
      new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, dest_op, t[7], t[2]);
  } else {
    new_insns[n++] = MIR_new_insn (ctx, MIR_UEXT32, t[0], src_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, mag_op, MIR_new_int_op (ctx, (int64_t) magic));
    new_insns[n++] = MIR_new_insn (ctx, MIR_MUL, t[1], t[0], mag_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, sh_op, MIR_new_int_op (ctx, sh));
    new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, dest_op, t[1], sh_op);
  }
  for (i = 0; i < n; i++) {
    if (new_insns[i]->nops > 1) new_insns[i]->ops[1].data = NULL;
    if (new_insns[i]->nops > 2) new_insns[i]->ops[2].data = NULL;
    gen_add_insn_before (gen_ctx, insn, new_insns[i]);
  }
  if (signed_p) {
    add_ssa_edge (gen_ctx, se_src->def, se_src->def_op_num, new_insns[0]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[0]->data, 0, new_insns[2]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[1]->data, 0, new_insns[2]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[0]->data, 0, new_insns[3]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[3]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[3]->data, 0, new_insns[4]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[4]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[4]->data, 0, new_insns[6]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[5]->data, 0, new_insns[6]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[6]->data, 0, new_insns[8]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[7]->data, 0, new_insns[8]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[8]->data, 0, new_insns[9]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[9]->data, 2);
    if (dneg) {
      add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[10]->data, 1);
      add_ssa_edge (gen_ctx, new_insns[9]->data, 0, new_insns[10]->data, 2);
    } else {
      add_ssa_edge (gen_ctx, new_insns[9]->data, 0, new_insns[10]->data, 1);
      add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[10]->data, 2);
    }
  } else {
    add_ssa_edge (gen_ctx, se_src->def, se_src->def_op_num, new_insns[0]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[0]->data, 0, new_insns[2]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[1]->data, 0, new_insns[2]->data, 2);
    add_ssa_edge (gen_ctx, new_insns[2]->data, 0, new_insns[4]->data, 1);
    add_ssa_edge (gen_ctx, new_insns[3]->data, 0, new_insns[4]->data, 2);
  }
  redirect_def (gen_ctx, insn, new_insns[n - 1], FALSE);
  DEBUG (2, {
    for (i = 0; i < n; i++) {
      fprintf (debug_file, i == 0 ? "      adding " : "        and ");
      print_bb_insn (gen_ctx, new_insns[i]->data, TRUE);
    }
    fprintf (debug_file, "        and deleting ");
    print_bb_insn (gen_ctx, insn->data, TRUE);
  });
  ssa_delete_insn (gen_ctx, insn);
  return new_insns[n - 1];
}

static MIR_op_t gen_temp_i64 (gen_ctx_t gen_ctx) {
  return _MIR_new_var_op (gen_ctx->ctx,
                          gen_new_temp_reg (gen_ctx, MIR_T_I64, curr_func_item->u.func));
}

/* Granlund-Montgomery unsigned 64-bit magic: n/d = (umulh(n,M)+n)>>post
   when add_p, else umulh(n,M)>>post.  add_p uses the overflow-safe
   ((n-q)>>1)+q >> (post-1) form. */
static int udiv64_params (uint64_t d, uint64_t *magic, int *post, int *add_p) {
#if !defined(__SIZEOF_INT128__)
  (void) d;
  (void) magic;
  (void) post;
  (void) add_p;
  return FALSE;
#else
  uint64_t all1, nc, rem_2p_m1, inner;
  int p;
  unsigned __int128 two_p, m, nc_inner, two64;

  if (d <= 1) return FALSE;
  all1 = ~(uint64_t) 0;
  nc = all1 - all1 % d;
  two64 = (unsigned __int128) 1 << 64;
  for (p = 64; p < 128; p++) {
    two_p = (unsigned __int128) 1 << p;
    rem_2p_m1 = (uint64_t) ((two_p - 1) % d);
    inner = d - 1 - rem_2p_m1;
    nc_inner = (unsigned __int128) nc * inner;
    if (two_p > nc_inner) {
      m = (two_p + d - 1 - rem_2p_m1) / d;
      if (m >= two64) {
        *magic = (uint64_t) (m - two64);
        *add_p = TRUE;
      } else {
        *magic = (uint64_t) m;
        *add_p = FALSE;
      }
      *post = p - 64;
      return TRUE;
    }
  }
  return FALSE;
#endif
}

/* dest = high 64 bits of unsigned a*b, via 32-bit partial products. */
static int emit_umulh (gen_ctx_t gen_ctx, MIR_insn_t *ns, int n, MIR_op_t dest, MIR_op_t a,
                       MIR_op_t b) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_op_t sh = gen_temp_i64 (gen_ctx), a0 = gen_temp_i64 (gen_ctx), a1 = gen_temp_i64 (gen_ctx);
  MIR_op_t b0 = gen_temp_i64 (gen_ctx), b1 = gen_temp_i64 (gen_ctx), w0 = gen_temp_i64 (gen_ctx);
  MIR_op_t w0h = gen_temp_i64 (gen_ctx), uv = gen_temp_i64 (gen_ctx), t = gen_temp_i64 (gen_ctx);
  MIR_op_t w1 = gen_temp_i64 (gen_ctx), w2 = gen_temp_i64 (gen_ctx), p = gen_temp_i64 (gen_ctx);
  MIR_op_t s = gen_temp_i64 (gen_ctx), ph = gen_temp_i64 (gen_ctx), hi = gen_temp_i64 (gen_ctx);
  MIR_op_t h2 = gen_temp_i64 (gen_ctx);

  ns[n++] = MIR_new_insn (ctx, MIR_MOV, sh, MIR_new_int_op (ctx, 32));
  ns[n++] = MIR_new_insn (ctx, MIR_UEXT32, a0, a);
  ns[n++] = MIR_new_insn (ctx, MIR_URSH, a1, a, sh);
  ns[n++] = MIR_new_insn (ctx, MIR_UEXT32, b0, b);
  ns[n++] = MIR_new_insn (ctx, MIR_URSH, b1, b, sh);
  ns[n++] = MIR_new_insn (ctx, MIR_MUL, w0, a0, b0);
  ns[n++] = MIR_new_insn (ctx, MIR_URSH, w0h, w0, sh);
  ns[n++] = MIR_new_insn (ctx, MIR_MUL, uv, a1, b0);
  ns[n++] = MIR_new_insn (ctx, MIR_ADD, t, uv, w0h);
  ns[n++] = MIR_new_insn (ctx, MIR_UEXT32, w1, t);
  ns[n++] = MIR_new_insn (ctx, MIR_URSH, w2, t, sh);
  ns[n++] = MIR_new_insn (ctx, MIR_MUL, p, a0, b1);
  ns[n++] = MIR_new_insn (ctx, MIR_ADD, s, p, w1);
  ns[n++] = MIR_new_insn (ctx, MIR_URSH, ph, s, sh);
  ns[n++] = MIR_new_insn (ctx, MIR_MUL, hi, a1, b1);
  ns[n++] = MIR_new_insn (ctx, MIR_ADD, h2, hi, w2);
  ns[n++] = MIR_new_insn (ctx, MIR_ADD, dest, h2, ph);
  return n;
}

static void wire_new_insns_ssa (gen_ctx_t gen_ctx, MIR_insn_t *ns, int n, ssa_edge_t se_src,
                                MIR_reg_t src_reg) {
  int i, j, def_op;
  size_t op;
  bb_insn_t def;
  MIR_reg_t reg;

  for (i = 0; i < n; i++) {
    for (op = 1; op < ns[i]->nops; op++) {
      if (ns[i]->ops[op].mode != MIR_OP_VAR) continue;
      reg = ns[i]->ops[op].u.var;
      def = NULL;
      def_op = 0;
      for (j = i - 1; j >= 0; j--) {
        if (ns[j]->ops[0].mode == MIR_OP_VAR && ns[j]->ops[0].u.var == reg) {
          def = ns[j]->data;
          def_op = 0;
          break;
        }
      }
      if (def == NULL && se_src != NULL && reg == src_reg) {
        def = se_src->def;
        def_op = se_src->def_op_num;
      }
      gen_assert (def != NULL);
      ns[i]->ops[op].data = NULL;
      add_ssa_edge (gen_ctx, def, def_op, ns[i]->data, (int) op);
    }
  }
}

/* 64-bit const div: UDIV/DIV via umulh magic.  Kills VdbeExec (pOp-aOp)/24 idiv. */
static MIR_insn_t transform_div64_imm (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t new_insns[48];
  MIR_op_t src_op, dest_op, n_op, mag_op, q_op, t_op, sh_op, sign_op, x_op;
  ssa_edge_t se_src;
  int64_t cs;
  uint64_t du, magic;
  int n, i, signed_p, dneg, post, add_p;

  if (insn->code != MIR_UDIV && insn->code != MIR_DIV) return insn;
  if (insn->ops[0].mode != MIR_OP_VAR || insn->ops[1].mode != MIR_OP_VAR
      || insn->ops[2].mode != MIR_OP_VAR)
    return insn;
  se_src = insn->ops[1].data;
  if (se_src == NULL) return insn;
  signed_p = insn->code == MIR_DIV;
  dneg = 0;
  if (signed_p) {
    if (!mov_int_op (insn->ops[2].data, &cs)) return insn;
    if (cs == 0 || cs == 1 || cs == -1 || cs == INT64_MIN) return insn;
    if (cs < 0) {
      dneg = 1;
      cs = -cs;
    }
    du = (uint64_t) cs;
  } else {
    MIR_op_t *op;
    if (insn->ops[2].data == NULL || se_src == NULL) return insn;
    if (((ssa_edge_t) insn->ops[2].data)->def->insn->code != MIR_MOV) return insn;
    op = &((ssa_edge_t) insn->ops[2].data)->def->insn->ops[1];
    if (op->mode != MIR_OP_INT && op->mode != MIR_OP_UINT) return insn;
    du = op->u.u;
    if (du <= 1) return insn;
  }
  if ((du & (du - 1)) == 0) return insn; /* power of two: transform_mul_div */
  if (!udiv64_params (du, &magic, &post, &add_p)) return insn;
  src_op = insn->ops[1];
  src_op.data = NULL;
  dest_op = insn->ops[0];
  n = 0;
  n_op = src_op;
  if (signed_p) {
    /* sign=n>>63; abs=(n^sign)-sign */
    t_op = gen_temp_i64 (gen_ctx);
    sign_op = gen_temp_i64 (gen_ctx);
    x_op = gen_temp_i64 (gen_ctx);
    n_op = gen_temp_i64 (gen_ctx);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, t_op, MIR_new_int_op (ctx, 63));
    new_insns[n++] = MIR_new_insn (ctx, MIR_RSH, sign_op, src_op, t_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_XOR, x_op, src_op, sign_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, n_op, x_op, sign_op);
  }
  mag_op = gen_temp_i64 (gen_ctx);
  new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, mag_op, MIR_new_uint_op (ctx, magic));
  if (!signed_p && !add_p && post == 0)
    q_op = dest_op;
  else
    q_op = gen_temp_i64 (gen_ctx);
  n = emit_umulh (gen_ctx, new_insns, n, q_op, n_op, mag_op);
  if (add_p) {
    MIR_op_t diff = gen_temp_i64 (gen_ctx), one = gen_temp_i64 (gen_ctx);
    MIR_op_t half = gen_temp_i64 (gen_ctx), sum = gen_temp_i64 (gen_ctx);

    new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, diff, n_op, q_op);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, one, MIR_new_int_op (ctx, 1));
    new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, half, diff, one);
    if (!signed_p && post <= 1)
      sum = dest_op;
    else
      sum = gen_temp_i64 (gen_ctx);
    new_insns[n++] = MIR_new_insn (ctx, MIR_ADD, sum, half, q_op);
    if (post > 1) {
      sh_op = gen_temp_i64 (gen_ctx);
      new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, sh_op, MIR_new_int_op (ctx, post - 1));
      if (!signed_p)
        new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, dest_op, sum, sh_op);
      else {
        q_op = gen_temp_i64 (gen_ctx);
        new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, q_op, sum, sh_op);
      }
    } else if (signed_p) {
      q_op = sum;
    }
  } else if (post > 0) {
    sh_op = gen_temp_i64 (gen_ctx);
    new_insns[n++] = MIR_new_insn (ctx, MIR_MOV, sh_op, MIR_new_int_op (ctx, post));
    if (!signed_p)
      new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, dest_op, q_op, sh_op);
    else {
      MIR_op_t q2 = gen_temp_i64 (gen_ctx);

      new_insns[n++] = MIR_new_insn (ctx, MIR_URSH, q2, q_op, sh_op);
      q_op = q2;
    }
  }
  if (signed_p) {
    MIR_op_t qx = gen_temp_i64 (gen_ctx);

    new_insns[n++] = MIR_new_insn (ctx, MIR_XOR, qx, q_op, sign_op);
    if (dneg)
      new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, dest_op, sign_op, qx);
    else
      new_insns[n++] = MIR_new_insn (ctx, MIR_SUB, dest_op, qx, sign_op);
  }
  gen_assert (n <= 48);
  for (i = 0; i < n; i++) {
    if (new_insns[i]->nops > 1) new_insns[i]->ops[1].data = NULL;
    if (new_insns[i]->nops > 2) new_insns[i]->ops[2].data = NULL;
    gen_add_insn_before (gen_ctx, insn, new_insns[i]);
  }
  wire_new_insns_ssa (gen_ctx, new_insns, n, se_src, src_op.u.var);
  redirect_def (gen_ctx, insn, new_insns[n - 1], FALSE);
  DEBUG (2, {
    for (i = 0; i < n; i++) {
      fprintf (debug_file, i == 0 ? "      adding " : "        and ");
      print_bb_insn (gen_ctx, new_insns[i]->data, TRUE);
    }
    fprintf (debug_file, "        and deleting ");
    print_bb_insn (gen_ctx, insn->data, TRUE);
  });
  ssa_delete_insn (gen_ctx, insn);
  return new_insns[n - 1];
}

static int get_ext_params (MIR_insn_code_t code, int *sign_p) {
  *sign_p = code == MIR_EXT8 || code == MIR_EXT16 || code == MIR_EXT32;
  switch (code) {
  case MIR_EXT8:
  case MIR_UEXT8: return 8;
  case MIR_EXT16:
  case MIR_UEXT16: return 16;
  case MIR_EXT32:
  case MIR_UEXT32: return 32;
  default: return 0;
  }
}

static int cmp_res64_p (MIR_insn_code_t cmp_code) {
  switch (cmp_code) {
#define REP_SEP :
#define CASE_EL(e) case MIR_##e
    REP4 (CASE_EL, EQ, FEQ, DEQ, LDEQ)
      : REP4 (CASE_EL, NE, FNE, DNE, LDNE)
      : REP5 (CASE_EL, LT, ULT, FLT, DLT, LDLT)
      : REP5 (CASE_EL, LE, ULE, FLE, DLE, LDLE)
      : REP5 (CASE_EL, GT, UGT, FGT, DGT, LDGT)
      : REP5 (CASE_EL, GE, UGE, FGE, DGE, LDGE) : return TRUE;
#undef REP_SEP
  default: return FALSE;
  }
}

static int insn_code_low32_p (MIR_insn_code_t code) {
  switch (code) {
  case MIR_ADDS:
  case MIR_SUBS:
  case MIR_MULS:
  case MIR_DIVS:
  case MIR_UDIVS:
  case MIR_MODS:
  case MIR_UMODS:
  case MIR_ANDS:
  case MIR_ORS:
  case MIR_XORS:
  case MIR_LSHS:
  case MIR_RSHS:
  case MIR_URSHS:
  case MIR_NEGS:
  case MIR_EQS:
  case MIR_NES:
  case MIR_LTS:
  case MIR_LES:
  case MIR_GTS:
  case MIR_GES:
  case MIR_ULTS:
  case MIR_ULES:
  case MIR_UGTS:
  case MIR_UGES:
  case MIR_ADDOS:
  case MIR_SUBOS:
  case MIR_MULOS:
  case MIR_UMULOS:
  case MIR_BTS:
  case MIR_BFS:
  case MIR_BEQS:
  case MIR_BNES:
  case MIR_BLTS:
  case MIR_BLES:
  case MIR_BGTS:
  case MIR_BGES:
  case MIR_UBLTS:
  case MIR_UBLES:
  case MIR_UBGTS:
  case MIR_UBGES:
  case MIR_EXT8:
  case MIR_EXT16:
  case MIR_EXT32:
  case MIR_UEXT8:
  case MIR_UEXT16:
  case MIR_UEXT32: return TRUE;
  default: return FALSE;
  }
}

static int insn_use_low32_p (MIR_insn_t insn, int op_num) {
  MIR_type_t t;

  if (op_num < 0 || (size_t) op_num >= insn->nops) return FALSE;
  if (insn->ops[op_num].mode == MIR_OP_VAR_MEM) return FALSE;
  if (insn_code_low32_p (insn->code)) return TRUE;
  if (move_code_p (insn->code) && insn->ops[0].mode == MIR_OP_VAR_MEM) {
    t = insn->ops[0].u.var_mem.type;
    return t == MIR_T_I8 || t == MIR_T_U8 || t == MIR_T_I16 || t == MIR_T_U16 || t == MIR_T_I32
           || t == MIR_T_U32;
  }
  return FALSE;
}

static int all_uses_low32_p (ssa_edge_t list) {
  ssa_edge_t se;

  if (list == NULL) return FALSE;
  for (se = list; se != NULL; se = se->next_use)
    if (!insn_use_low32_p (se->use->insn, se->use_op_num)) return FALSE;
  return TRUE;
}

/* Cheap non-negativity for EXT32→UEXT32 (x86 movl vs movslq). */
static int known_nonneg_p (ssa_edge_t se) {
  MIR_insn_t def;
  int64_t c;
  int hops = 0;

  while (se != NULL && hops++ < 8) {
    def = se->def->insn;
    if (move_p (def)) {
      se = def->ops[1].data;
      continue;
    }
    if (def->code == MIR_MOV && mov_int_op (se, &c)) return c >= 0;
    if (def->code == MIR_UEXT8 || def->code == MIR_UEXT16 || def->code == MIR_UEXT32) return TRUE;
    if (cmp_res64_p (def->code)) return TRUE;
    if (def->code == MIR_URSH || def->code == MIR_URSHS) return TRUE;
    if ((def->code == MIR_AND || def->code == MIR_ANDS) && mov_int_op (def->ops[2].data, &c)
        && (c & (int64_t) 0xffffffff80000000LL) == 0)
      return TRUE;
    return FALSE;
  }
  return FALSE;
}

static void copy_prop (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t insn, def_insn, new_insn, mov_insn;
  MIR_op_t temp_op;
  bb_insn_t bb_insn, next_bb_insn, def;
  ssa_edge_t se, se2;
  int op_num, w, w2, sign_p, sign2_p;
  MIR_reg_t var, reg, new_reg, src_reg;
  insn_var_iterator_t iter;
  bb_insn_t last_bb_insn = NULL;
  int reprocess_n = 0;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
      next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
      /* The ext rewrites below process an insn again (next_bb_insn =
         bb_insn).  In an unreachable cycle of copies and exts (GVN folded
         its entry) copy propagation and the ext-of-ext fold undo each other
         forever: `ext c, b@1` -> `ext c, b` -> `ext c, b@1` ...  Cap it. */
      if (bb_insn != last_bb_insn) {
        last_bb_insn = bb_insn;
        reprocess_n = 0;
      } else if (++reprocess_n > 16) {
        continue;
      }
      insn = bb_insn->insn;
      if (MIR_addr_code_p (insn->code)) {
        continue; /* no input reg propagation */
      }
      FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
        if (var <= MAX_HARD_REG) continue;
        reg = var;
        for (int n = 0; n < 30; n++) { /* unreachable code can create loops in copies */
          se = insn->ops[op_num].data;
          def = se->def;
          if (def->bb->index == 0) break; /* arg init or undef insn */
          def_insn = def->insn;
          if (!move_p (def_insn) || def_insn->ops[0].u.var == def_insn->ops[1].u.var) break;
          src_reg = def_insn->ops[1].u.var;
          gen_assert (src_reg > MAX_HARD_REG);
          if (MIR_reg_hard_reg_name (ctx, def_insn->ops[0].u.var - MAX_HARD_REG, func)
              != MIR_reg_hard_reg_name (ctx, src_reg - MAX_HARD_REG, func))
            break;
          DEBUG (2, {
            fprintf (debug_file, "  Propagate from copy insn ");
            print_bb_insn (gen_ctx, def, FALSE);
          });
          new_reg = def_insn->ops[1].u.var;
          gen_assert (reg > MAX_HARD_REG && new_reg > MAX_HARD_REG);
          remove_ssa_edge (gen_ctx, se);
          se = def_insn->ops[1].data;
          add_ssa_edge (gen_ctx, se->def, se->def_op_num, bb_insn, op_num);
          rename_op_reg (gen_ctx, &insn->ops[op_num], reg, new_reg, insn, TRUE);
          reg = new_reg;
        }
      }
      if (move_p (insn) && insn->ops[0].data != NULL && (se = insn->ops[1].data) != NULL
          && se->def == DLIST_PREV (bb_insn_t, bb_insn)
          && (se = se->def->insn->ops[se->def_op_num].data) != NULL && se->next_use != NULL
          && se->next_use->next_use == NULL
          && (se->use == DLIST_NEXT (bb_insn_t, bb_insn)
              || se->next_use->use == DLIST_NEXT (bb_insn_t, bb_insn))) {
        /* a = ...; non-dead insn: b = a; ... = a & only two uses of a =>  b = ...; ... = b */
        MIR_op_t *def_op_ref = &se->def->insn->ops[se->def_op_num];
        remove_ssa_edge (gen_ctx, insn->ops[1].data);
        se = def_op_ref->data;
        gen_assert (se != NULL && se->next_use == NULL
                    && se->use == DLIST_NEXT (bb_insn_t, bb_insn));
        def_op_ref->u.var = insn->ops[0].u.var;
        MIR_op_t *use_op_ref = &se->use->insn->ops[se->use_op_num];
        gen_assert (use_op_ref->mode == MIR_OP_VAR || use_op_ref->mode == MIR_OP_VAR_MEM);
        if (use_op_ref->mode == MIR_OP_VAR)
          use_op_ref->u.var = def_op_ref->u.var;
        else
          use_op_ref->u.var_mem.base = def_op_ref->u.var;
        change_ssa_edge_list_def (insn->ops[0].data, se->def, se->def_op_num, MIR_NON_VAR,
                                  MIR_NON_VAR);
        se->next_use = insn->ops[0].data;
        se->next_use->prev_use = se;
        insn->ops[0].data = insn->ops[1].data = NULL;
        DEBUG (2, {
          fprintf (debug_file, "    Remove move %-5lu", (unsigned long) bb_insn->index);
          print_bb_insn (gen_ctx, bb_insn, FALSE);
        });
        gen_delete_insn (gen_ctx, insn);
        continue;
      }
      insn = transform_mul_div (gen_ctx, insn);
      insn = transform_mul_imm (gen_ctx, insn);
      insn = transform_ident_imm (gen_ctx, insn);
      insn = transform_div_imm (gen_ctx, insn);
      insn = transform_div64_imm (gen_ctx, insn);
      bb_insn = insn->data;
      w = get_ext_params (insn->code, &sign_p);
      if (w == 0 || insn->ops[1].mode != MIR_OP_VAR) continue;
      se = insn->ops[1].data;
      /* An ext of its own result (`ext a, a` in a loop GVN cut off): the
         ext-of-ext fold below would drop the only input edge and read it. */
      if (se->def == bb_insn) continue;
      def_insn = se->def->insn;
      if (cmp_res64_p (def_insn->code)) {
        DEBUG (2, {
          fprintf (debug_file, "    Change code of insn %lu ", (unsigned long) bb_insn->index);
          MIR_output_insn (ctx, debug_file, insn, func, FALSE);
          fprintf (debug_file, "    to move\n");
        });
        insn->code = MIR_MOV;
        next_bb_insn = bb_insn; /* process the new move */
        continue;
      }
      if (w == 32 && all_uses_low32_p (insn->ops[0].data)) {
        DEBUG (2, {
          fprintf (debug_file, "    Drop ext32 of insn %lu (low32 uses only)\n",
                   (unsigned long) bb_insn->index);
        });
        insn = replace_bin_with_mov (gen_ctx, insn, 1);
        bb_insn = insn->data;
        continue;
      }
      if (w == 32 && sign_p && known_nonneg_p (se)) {
        DEBUG (2, {
          fprintf (debug_file, "    Change ext32 of insn %lu to uext32 (nonneg)\n",
                   (unsigned long) bb_insn->index);
        });
        insn->code = MIR_UEXT32;
        next_bb_insn = bb_insn;
        continue;
      }
      w2 = get_ext_params (def_insn->code, &sign2_p);
      if (w2 != 0 && w <= w2) {
        /* [u]ext2<w2> b,a; ...[u]ext1<w> c,b -> [u]ext1<w> c,a when <w> <= <w2>: */
        DEBUG (2, {
          fprintf (debug_file, "    Change code of insn %lu: before",
                   (unsigned long) bb_insn->index);
          MIR_output_insn (ctx, debug_file, insn, func, FALSE);
        });
        insn->ops[1].u.var = def_insn->ops[1].u.var;
        remove_ssa_edge (gen_ctx, se);
        se = def_insn->ops[1].data;
        add_ssa_edge (gen_ctx, se->def, se->def_op_num, bb_insn, 1);
        DEBUG (2, {
          fprintf (debug_file, "    after ");
          print_bb_insn (gen_ctx, bb_insn, FALSE);
        });
        next_bb_insn = bb_insn; /* process ext again */
        continue;
      } else if (w2 != 0 && w2 < w && (sign_p || !sign2_p)) { /* exclude ext<w2>, uext<w> pair */
        /* [u]ext1<w2> b,a; .. [u]ext<w> c,b -> .. [u]ext1<w2> c,a */
        DEBUG (2, {
          fprintf (debug_file, "    Change code of insn %lu: before",
                   (unsigned long) bb_insn->index);
          MIR_output_insn (ctx, debug_file, insn, func, FALSE);
        });
        insn->code = def_insn->code;
        insn->ops[1].u.var = def_insn->ops[1].u.var;
        remove_ssa_edge (gen_ctx, se);
        se = def_insn->ops[1].data;
        add_ssa_edge (gen_ctx, se->def, se->def_op_num, bb_insn, 1);
        DEBUG (2, {
          fprintf (debug_file, "    after ");
          print_bb_insn (gen_ctx, bb_insn, FALSE);
        });
        next_bb_insn = bb_insn; /* process ext again */
        continue;
      }
      if (!sign_p && (def_insn->code == MIR_AND || def_insn->code == MIR_ANDS)) {
        if ((se2 = def_insn->ops[1].data) != NULL && (mov_insn = se2->def->insn)->code == MIR_MOV
            && (mov_insn->ops[1].mode == MIR_OP_INT || mov_insn->ops[1].mode == MIR_OP_UINT))
          SWAP (def_insn->ops[1], def_insn->ops[2], temp_op);
        if ((se2 = def_insn->ops[2].data) == NULL || (mov_insn = se2->def->insn)->code != MIR_MOV
            || (mov_insn->ops[1].mode != MIR_OP_INT && mov_insn->ops[1].mode != MIR_OP_UINT))
          continue;
        /* r2 defined by this very ext: a cycle only an unreachable block can
           hold (GVN folded its entry).  The new and would take its r2 edge
           from the insn deleted below. */
        if ((se2 = def_insn->ops[1].data) == NULL || se2->def == bb_insn) continue;
        uint64_t c1 = mov_insn->ops[1].u.u;
        uint64_t c2 = w == 8 ? 0xff : w == 16 ? 0xffff : 0xffffffff;
        /* and r1,r2,c1; ... uext r, r1 => and r1,r2,c1; ... mov t, c1 & c2; and r, r2, t */
        DEBUG (2, {
          fprintf (debug_file, "    Change code of insn %lu ", (unsigned long) bb_insn->index);
          MIR_output_insn (ctx, debug_file, insn, func, FALSE);
        });
        new_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
        mov_insn = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, new_reg),
                                 MIR_new_int_op (ctx, c1 & c2));
        gen_add_insn_before (gen_ctx, insn, mov_insn);
        new_insn = MIR_new_insn (ctx, MIR_AND, insn->ops[0], /* include ssa def list */
                                 _MIR_new_var_op (ctx, def_insn->ops[1].u.var),
                                 _MIR_new_var_op (ctx, new_reg));
        gen_add_insn_before (gen_ctx, insn, new_insn);
        remove_ssa_edge (gen_ctx, se);                                /* r1 */
        add_ssa_edge (gen_ctx, mov_insn->data, 0, new_insn->data, 2); /* t */
        se = def_insn->ops[1].data;
        add_ssa_edge (gen_ctx, se->def, se->def_op_num, new_insn->data, 1); /* r2 */
        insn->ops[0].data = NULL;
        change_ssa_edge_list_def (new_insn->ops[0].data, new_insn->data, 0, MIR_NON_VAR,
                                  MIR_NON_VAR); /* r */
        ssa_delete_insn (gen_ctx, insn);
        DEBUG (2, {
          fprintf (debug_file, " on ");
          MIR_output_insn (ctx, debug_file, mov_insn, func, FALSE);
          fprintf (debug_file, " and ");
          MIR_output_insn (ctx, debug_file, new_insn, func, TRUE);
        });
      }
    }
  }
}

/* New Page */

/* Removing redundant insns through GVN.  */

typedef struct expr {
  MIR_insn_t insn;
  uint32_t num;       /* the expression number (0, 1 ...) */
  MIR_reg_t temp_reg; /* 0 initially and reg used to remove redundant expr */
} *expr_t;

DEF_VARR (expr_t);
DEF_HTAB (expr_t);

typedef struct mem_expr {
  MIR_insn_t insn;    /* load or store */
  uint32_t mem_num;   /* the memory expression number (0, 1 ...) */
  MIR_reg_t temp_reg; /* 0 initially and reg used to remove redundant load/store */
  struct mem_expr *next;
} *mem_expr_t;

DEF_VARR (mem_expr_t);
DEF_HTAB (mem_expr_t);

struct insn_nop_pair {
  bb_insn_t bb_insn;
  size_t nop;
};
typedef struct insn_nop_pair insn_nop_pair_t;

DEF_VARR (insn_nop_pair_t);

struct gvn_ctx {
  MIR_insn_t temp_mem_insn;
  VARR (expr_t) * exprs; /* the expr number -> expression */
  VARR (mem_expr_t) * mem_exprs;
  HTAB (expr_t) * expr_tab; /* keys: insn code and input operands */
  /* keys: gvn val of memory address -> list of mem exprs: last added is the first */
  HTAB (mem_expr_t) * mem_expr_tab;
  VARR (insn_nop_pair_t) * insn_nop_pairs;
};

#define temp_mem_insn gen_ctx->gvn_ctx->temp_mem_insn
#define exprs gen_ctx->gvn_ctx->exprs
#define mem_exprs gen_ctx->gvn_ctx->mem_exprs
#define expr_tab gen_ctx->gvn_ctx->expr_tab
#define mem_expr_tab gen_ctx->gvn_ctx->mem_expr_tab
#define insn_nop_pairs gen_ctx->gvn_ctx->insn_nop_pairs

static void dom_con_func_0 (bb_t bb) { bitmap_clear (bb->dom_in); }

static int dom_con_func_n (gen_ctx_t gen_ctx, bb_t bb) {
  edge_t e, head;
  bitmap_t prev_dom_in = temp_bitmap;

  bitmap_copy (prev_dom_in, bb->dom_in);
  head = DLIST_HEAD (in_edge_t, bb->in_edges);
  bitmap_copy (bb->dom_in, head->src->dom_out);
  for (e = DLIST_NEXT (in_edge_t, head); e != NULL; e = DLIST_NEXT (in_edge_t, e))
    bitmap_and (bb->dom_in, bb->dom_in, e->src->dom_out); /* dom_in &= dom_out */
  return !bitmap_equal_p (bb->dom_in, prev_dom_in);
}

static int dom_trans_func (gen_ctx_t gen_ctx, bb_t bb) {
  bitmap_clear (temp_bitmap);
  bitmap_set_bit_p (temp_bitmap, bb->index);
  return bitmap_ior (bb->dom_out, bb->dom_in, temp_bitmap);
}

static void calculate_dominators (gen_ctx_t gen_ctx) {
  bb_t entry_bb = DLIST_HEAD (bb_t, curr_cfg->bbs);

  bitmap_clear (entry_bb->dom_out);
  for (bb_t bb = DLIST_NEXT (bb_t, entry_bb); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    bitmap_set_bit_range_p (bb->dom_out, 0, curr_bb_index);
  solve_dataflow (gen_ctx, TRUE, dom_con_func_0, dom_con_func_n, dom_trans_func);
}

#define mem_av_in in
#define mem_av_out out

static int may_alias_p (gen_ctx_t gen_ctx, MIR_alias_t alias1, MIR_alias_t alias2,
                        MIR_alias_t nonalias1, MIR_alias_t nonalias2) {
  return (alias1 == 0 || alias2 == 0 || alias1 == alias2
          || MIR_alias_conflict_p (gen_ctx->ctx, alias1, alias2))
         && (nonalias1 == 0 || nonalias2 == 0 || nonalias1 != nonalias2);
}

static int may_mem_alias_p (gen_ctx_t gen_ctx, const MIR_op_t *mem1, const MIR_op_t *mem2) {
  gen_assert (mem1->mode == MIR_OP_VAR_MEM && mem2->mode == MIR_OP_VAR_MEM);
  return may_alias_p (gen_ctx, mem1->u.var_mem.alias, mem2->u.var_mem.alias,
                      mem1->u.var_mem.nonalias, mem2->u.var_mem.nonalias);
}

/* Walk address SSA through copies and ±const to a MUST_ALLOCA / ALLOCA def.
   Used before GVN has finished setting alloca_flag on ADD of alloca. */
static int ssa_addr_must_alloca_p (ssa_edge_t se) {
  MIR_insn_t di;
  int64_t dummy;
  int hops;

  for (hops = 0; se != NULL && hops < 64; hops++) {
    if (se->def->alloca_flag & MUST_ALLOCA) return TRUE;
    di = se->def->insn;
    if (di->code == MIR_ALLOCA) return TRUE;
    if (move_p (di)) {
      se = di->ops[1].data;
      continue;
    }
    if ((di->code == MIR_ADD || di->code == MIR_ADDS || di->code == MIR_SUB || di->code == MIR_SUBS)
        && di->nops >= 3 && mov_int_op (di->ops[2].data, &dummy)) {
      se = di->ops[1].data;
      continue;
    }
    /* const + addr: the front end emits `mov t, 16; add t, t, fp` for &local */
    if ((di->code == MIR_ADD || di->code == MIR_ADDS) && di->nops >= 3
        && mov_int_op (di->ops[1].data, &dummy)) {
      se = di->ops[2].data;
      continue;
    }
    return FALSE;
  }
  return FALSE;
}

static int alloca_arg_p (gen_ctx_t gen_ctx MIR_UNUSED, MIR_insn_t call_insn) {
  MIR_proto_t proto;
  ssa_edge_t se;

  gen_assert (MIR_call_code_p (call_insn->code) && call_insn->ops[0].mode == MIR_OP_REF
              && call_insn->ops[0].u.ref->item_type == MIR_proto_item);
  proto = call_insn->ops[0].u.ref->u.proto;
  for (size_t i = proto->nres + 1; i < call_insn->nops; i++) {
    if (call_insn->ops[i].mode != MIR_OP_VAR && call_insn->ops[i].mode != MIR_OP_VAR_MEM) continue;
    if ((se = call_insn->ops[i].data) == NULL) continue;
    if ((se->def->alloca_flag & MUST_ALLOCA) || (se->def->alloca_flag & MAY_ALLOCA)
        || ssa_addr_must_alloca_p (se))
      return TRUE;
  }
  return FALSE;
}

static MIR_op_t *insn_mem_op (MIR_insn_t insn) {
  if (insn->ops[0].mode == MIR_OP_VAR_MEM) return &insn->ops[0];
  if (insn->nops > 1 && insn->ops[1].mode == MIR_OP_VAR_MEM) return &insn->ops[1];
  return NULL;
}

/* Extract (alloca_def, byte_offset, access_size) when MEM_OP is a constant-offset
   scalar access into a MIR_ALLOCA.  Safe to call during SSA passes only. */
static int ssa_mem_alloca_range (gen_ctx_t gen_ctx, const MIR_op_t *mem_op,
                                 bb_insn_t *base_out, int64_t *off_out, int64_t *size_out) {
  int64_t sz, off, c;
  ssa_edge_t se;
  MIR_insn_t di;

  if (mem_op == NULL || mem_op->mode != MIR_OP_VAR_MEM || mem_op->u.var_mem.index != MIR_NON_VAR)
    return FALSE;
  sz = (int64_t) _MIR_type_size (gen_ctx->ctx, mem_op->u.var_mem.type);
  if (sz <= 0) return FALSE;
  off = mem_op->u.var_mem.disp;
  se = (ssa_edge_t) mem_op->data;
  for (int hops = 0; se != NULL && hops < 64; hops++) {
    di = se->def->insn;
    if (di->code == MIR_ALLOCA) {
      *base_out = se->def;
      *off_out = off;
      *size_out = sz;
      return TRUE;
    }
    if (move_p (di)) {
      se = (ssa_edge_t) di->ops[1].data;
      continue;
    }
    if ((di->code == MIR_ADD || di->code == MIR_SUB) && di->nops >= 3
        && mov_int_op (di->ops[2].data, &c)) {
      off += (di->code == MIR_SUB) ? -c : c;
      se = (ssa_edge_t) di->ops[1].data;
      continue;
    }
    if (di->code == MIR_ADD && di->nops >= 3 && mov_int_op (di->ops[1].data, &c)) {
      off += c;
      se = (ssa_edge_t) di->ops[2].data;
      continue;
    }
    return FALSE;
  }
  return FALSE;
}

/* True when M1 and M2 are provably non-overlapping constant-offset accesses to
   MIR_ALLOCA frames (different allocas, or disjoint byte intervals in the same
   alloca).  100% sound regardless of TBAA or escape state. */
static int ssa_mems_disjoint_alloca_p (gen_ctx_t gen_ctx, const MIR_op_t *m1, const MIR_op_t *m2) {
  bb_insn_t b1, b2;
  int64_t o1, s1, o2, s2;
  if (!ssa_mem_alloca_range (gen_ctx, m1, &b1, &o1, &s1)) return FALSE;
  if (!ssa_mem_alloca_range (gen_ctx, m2, &b2, &o2, &s2)) return FALSE;
  if (b1 != b2) return TRUE;
  return o1 + s1 <= o2 || o2 + s2 <= o1;
}

static int const_pool_mem_p (gen_ctx_t gen_ctx, const MIR_op_t *mem_op) {
  MIR_type_t mt;
  ssa_edge_t se;
  MIR_insn_t def;
  MIR_item_t ref;

  if (mem_op == NULL || mem_op->mode != MIR_OP_VAR_MEM) return FALSE;
  mt = mem_op->u.var_mem.type;
  if (mt != MIR_T_F && mt != MIR_T_D && mt != MIR_T_LD) return FALSE;
  if (mem_op->u.var_mem.disp != 0 || mem_op->u.var_mem.index != MIR_NON_VAR) return FALSE;
  if ((se = (ssa_edge_t) mem_op->data) == NULL) return FALSE;
  for (int hops = 0; se != NULL && hops < 8; hops++) {
    def = se->def->insn;
    if (def->code == MIR_MOV && def->ops[1].mode == MIR_OP_REF) {
      ref = def->ops[1].u.ref;
      return ref != NULL && ref->item_type == MIR_data_item && ref->u.data->name != NULL
             && _MIR_reserved_ref_name_p (gen_ctx->ctx, ref->u.data->name)
             && (ref->u.data->el_type == MIR_T_F || ref->u.data->el_type == MIR_T_D
                 || ref->u.data->el_type == MIR_T_LD);
    }
    if (move_p (def) && def->ops[1].mode == MIR_OP_VAR && def->ops[1].data != NULL) {
      se = (ssa_edge_t) def->ops[1].data;
      continue;
    }
    break;
  }
  return FALSE;
}

static void clobber_mem_av_keep_const (gen_ctx_t gen_ctx, bitmap_t mem_av) {
  size_t nel;
  bitmap_iterator_t bi;
  MIR_op_t *mem_ref;

  FOREACH_BITMAP_BIT (bi, mem_av, nel) {
    mem_ref = insn_mem_op (VARR_GET (mem_expr_t, mem_exprs, nel)->insn);
    if (!const_pool_mem_p (gen_ctx, mem_ref)) bitmap_clear_bit_p (mem_av, nel);
  }
}

/* Calls clobber heap; keep MUST_ALLOCA unless it escaped or is an argument,
   and always keep immutable float/double constant-pool loads (.lc*). */
static void clobber_mem_av_for_call (gen_ctx_t gen_ctx, bitmap_t mem_av, MIR_insn_t call_insn) {
  size_t nel;
  bitmap_iterator_t bi;
  MIR_op_t *mem_ref;

  if (full_escape_p || alloca_arg_p (gen_ctx, call_insn)) {
    clobber_mem_av_keep_const (gen_ctx, mem_av);
    return;
  }
  FOREACH_BITMAP_BIT (bi, mem_av, nel) {
    mem_ref = insn_mem_op (VARR_GET (mem_expr_t, mem_exprs, nel)->insn);
    if (const_pool_mem_p (gen_ctx, mem_ref)) continue;
    if (mem_ref == NULL || !ssa_addr_must_alloca_p (mem_ref->data)) bitmap_clear_bit_p (mem_av, nel);
  }
}

/* True for a call of setjmp / _setjmp / sigsetjmp / __sigsetjmp.  Such a call
   returns a second time (from longjmp) with the frame's memory as the try body
   left it, which the CFG doesn't show: a value forwarded from an unescaped
   alloca across it would come back stale. */
static int setjmp_call_p (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_op_t *op;
  MIR_item_t item = NULL;
  const char *name;
  ssa_edge_t se;

  if (!MIR_call_code_p (insn->code) || insn->nops < 2) return FALSE;
  op = &insn->ops[1];
  if (op->mode == MIR_OP_REF) {
    item = op->u.ref;
  } else if (op->mode == MIR_OP_VAR && (se = op->data) != NULL && se->def != NULL
             && move_code_p (se->def->insn->code) && se->def->insn->ops[1].mode == MIR_OP_REF) {
    item = se->def->insn->ops[1].u.ref;
  }
  if (item == NULL) return FALSE;
  name = MIR_item_name (gen_ctx->ctx, item);
  if (name == NULL) return FALSE;
  while (*name == '_') name++;
  return strcmp (name, "setjmp") == 0 || strcmp (name, "sigsetjmp") == 0;
}

static void compute_full_escape (gen_ctx_t gen_ctx) {
  full_escape_p = FALSE;
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    for (bb_insn_t bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      MIR_insn_t insn = bb_insn->insn;
      ssa_edge_t se;

      if (setjmp_call_p (gen_ctx, insn)) {
        full_escape_p = TRUE;
        return;
      }

      if (!move_code_p (insn->code) || insn->ops[0].mode != MIR_OP_VAR_MEM) continue;
      if (insn->ops[1].mode != MIR_OP_VAR) continue;
      if ((se = insn->ops[1].data) == NULL) continue;
      if ((se->def->alloca_flag & (MAY_ALLOCA | MUST_ALLOCA)) || ssa_addr_must_alloca_p (se)) {
        full_escape_p = TRUE;
        return;
      }
    }
  }
}

static void mem_av_con_func_0 (bb_t bb) { bitmap_clear (bb->mem_av_in); }

static int mem_av_con_func_n (gen_ctx_t gen_ctx, bb_t bb) {
  edge_t e, head;
  bitmap_t prev_mem_av_in = temp_bitmap;

  bitmap_copy (prev_mem_av_in, bb->mem_av_in);
  head = DLIST_HEAD (in_edge_t, bb->in_edges);
  bitmap_copy (bb->mem_av_in, head->src->mem_av_out);
  for (e = DLIST_NEXT (in_edge_t, head); e != NULL; e = DLIST_NEXT (in_edge_t, e))
    bitmap_and (bb->mem_av_in, bb->mem_av_in, e->src->mem_av_out); /* mem_av_in &= mem_av_out */
  return !bitmap_equal_p (bb->mem_av_in, prev_mem_av_in);
}

static int mem_av_trans_func (gen_ctx_t gen_ctx, bb_t bb) {
  int alias_p;
  size_t nel, nel2;
  MIR_insn_t insn, mem_insn;
  MIR_op_t *mem_ref;
  bitmap_iterator_t bi, bi2;
  bitmap_t prev_mem_av_out = temp_bitmap;

  bitmap_copy (prev_mem_av_out, bb->mem_av_out);
  bitmap_copy (bb->mem_av_out, bb->gen);
  /* A call still kills heap; MUST_ALLOCA from in survives unless the call
     took an alloca arg, stored alloca, or is an atomic.  Immutable .lc* FP
     constant-pool loads always survive. */
  FOREACH_BITMAP_BIT (bi, bb->mem_av_in, nel) {
    alias_p = FALSE;
    insn = VARR_GET (mem_expr_t, mem_exprs, nel)->insn;
    mem_ref = insn->ops[0].mode == MIR_OP_VAR_MEM ? &insn->ops[0] : &insn->ops[1];
    if (const_pool_mem_p (gen_ctx, mem_ref)) {
      bitmap_set_bit_p (bb->mem_av_out, nel);
      continue;
    }
    if (bb->call_p && (bb->call_alloca_p || !ssa_addr_must_alloca_p (mem_ref->data))) continue;
    FOREACH_BITMAP_BIT (bi2, bb->gen, nel2) { /* consider only stores */
      mem_insn = VARR_GET (mem_expr_t, mem_exprs, nel2)->insn;
      if (mem_insn->ops[0].mode == MIR_OP_VAR_MEM
          && !ssa_mems_disjoint_alloca_p (gen_ctx, mem_ref, &mem_insn->ops[0])
          && may_mem_alias_p (gen_ctx, mem_ref, &mem_insn->ops[0])) {
        alias_p = TRUE;
        break;
      }
    }
    if (!alias_p) bitmap_set_bit_p (bb->mem_av_out, nel);
  }
  return !bitmap_equal_p (bb->mem_av_out, prev_mem_av_out);
}

static void update_mem_availability (gen_ctx_t gen_ctx, bitmap_t mem_av, bb_insn_t mem_bb_insn) {
  size_t nel;
  bitmap_iterator_t bi;
  MIR_insn_t mem_insn;
  MIR_op_t *mem_ref = &mem_bb_insn->insn->ops[0];
  int ld_p;

  gen_assert (move_code_p (mem_bb_insn->insn->code));
  if ((ld_p = mem_ref->mode != MIR_OP_VAR_MEM)) mem_ref = &mem_bb_insn->insn->ops[1];
  gen_assert (mem_ref->mode == MIR_OP_VAR_MEM);
  FOREACH_BITMAP_BIT (bi, mem_av, nel) {
    mem_insn = VARR_GET (mem_expr_t, mem_exprs, nel)->insn;
    MIR_op_t *old_mem = &mem_insn->ops[mem_insn->ops[0].mode == MIR_OP_VAR_MEM ? 0 : 1];
    if (!ld_p && !const_pool_mem_p (gen_ctx, old_mem)
        && !ssa_mems_disjoint_alloca_p (gen_ctx, old_mem, mem_ref)
        && may_mem_alias_p (gen_ctx, old_mem, mem_ref))
      bitmap_clear_bit_p (mem_av, nel);
  }
  bitmap_set_bit_p (mem_av, mem_bb_insn->mem_index);
}

static void calculate_memory_availability (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;

  DEBUG (2, { fprintf (debug_file, "Calculate memory availability:\n"); });
  gen_assert (VARR_LENGTH (mem_expr_t, mem_exprs) == 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    DEBUG (2, { fprintf (debug_file, "  BB%lu:\n", (unsigned long) bb->index); });
    bitmap_clear (bb->gen);
    bb->call_alloca_p = FALSE;
    for (bb_insn_t bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      MIR_insn_t insn = bb_insn->insn;
      mem_expr_t e;
      size_t mem_num;

      if (MIR_atomic_code_p (insn->code)) {
        clobber_mem_av_keep_const (gen_ctx, bb->gen);
        bb->call_alloca_p = TRUE;
        continue;
      }
      if (MIR_call_code_p (insn->code)) {
        if (full_escape_p || alloca_arg_p (gen_ctx, insn)) {
          clobber_mem_av_keep_const (gen_ctx, bb->gen);
          bb->call_alloca_p = TRUE;
        } else {
          clobber_mem_av_for_call (gen_ctx, bb->gen, insn);
        }
        continue;
      }
      if (!move_code_p (insn->code)) continue;
      if (insn->ops[0].mode != MIR_OP_VAR_MEM && insn->ops[1].mode != MIR_OP_VAR_MEM) continue;
      mem_num = VARR_LENGTH (mem_expr_t, mem_exprs);
      bb_insn->mem_index = (uint32_t) mem_num;
      DEBUG (2, {
        fprintf (debug_file, "     Adding mem insn %-5llu:", (unsigned long long) mem_num);
        MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
      });
      e = gen_malloc (gen_ctx, sizeof (struct mem_expr));
      e->insn = bb_insn->insn;
      e->temp_reg = MIR_NON_VAR;
      e->mem_num = (uint32_t) mem_num;
      e->next = NULL;
      VARR_PUSH (mem_expr_t, mem_exprs, e);
      if (insn->ops[0].mode == MIR_OP_VAR_MEM || insn->ops[1].mode == MIR_OP_VAR_MEM)
        update_mem_availability (gen_ctx, bb->gen, bb_insn);
    }
    DEBUG (2, { output_bitmap (gen_ctx, "   Mem availabilty gen:", bb->gen, FALSE, NULL); });
  }
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    bitmap_set_bit_range_p (bb->mem_av_out, 0, VARR_LENGTH (mem_expr_t, mem_exprs));
  solve_dataflow (gen_ctx, TRUE, mem_av_con_func_0, mem_av_con_func_n, mem_av_trans_func);
  DEBUG (2, {
    fprintf (debug_file, "BB mem availability in/out:\n");
    for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
      fprintf (debug_file, "  BB%lu:\n", (unsigned long) bb->index);
      output_bitmap (gen_ctx, "    mem av in:", bb->mem_av_in, FALSE, NULL);
      output_bitmap (gen_ctx, "    mem av out:", bb->mem_av_out, FALSE, NULL);
    }
  });
}

#undef mem_av_in
#undef mem_av_out

static int op_eq (gen_ctx_t gen_ctx, MIR_op_t op1, MIR_op_t op2) {
  return MIR_op_eq_p (gen_ctx->ctx, op1, op2);
}

static int multi_out_insn_p (MIR_insn_t insn) {
  if (!MIR_call_code_p (insn->code)) return FALSE;
  gen_assert (insn->ops[0].u.ref->item_type == MIR_proto_item);
  return insn->ops[0].u.ref->u.proto->nres > 1;
}

static MIR_type_t canonic_mem_type (MIR_type_t type) {
  switch (type) {
  case MIR_T_U64: return MIR_T_I64;
#ifdef MIR_PTR32
  case MIR_T_P: return MIR_T_I32;
#else
  case MIR_T_P: return MIR_T_I64;
#endif
  default: return type;
  }
}

static int expr_eq (expr_t e1, expr_t e2, void *arg) {
  gen_ctx_t gen_ctx = arg;
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t insn1 = e1->insn, insn2 = e2->insn;
  size_t i, nops;
  int out_p;
  ssa_edge_t ssa_edge1, ssa_edge2;

  if (insn1->code != insn2->code) return FALSE;
  nops = MIR_insn_nops (gen_ctx->ctx, insn1);
  for (i = 0; i < nops; i++) {
    MIR_insn_op_mode (ctx, insn1, i, &out_p);
    if (out_p && insn1->ops[i].mode != MIR_OP_VAR_MEM) continue;
    if ((insn1->ops[i].mode != MIR_OP_VAR || insn2->ops[i].mode != MIR_OP_VAR)
        && (insn1->ops[i].mode != MIR_OP_VAR_MEM || insn2->ops[i].mode != MIR_OP_VAR_MEM)
        && !op_eq (gen_ctx, insn1->ops[i], insn2->ops[i]))
      return FALSE;
    ssa_edge1 = insn1->ops[i].data;
    ssa_edge2 = insn2->ops[i].data;
    if (ssa_edge1 != NULL && ssa_edge2 != NULL
        && (ssa_edge1->def->gvn_val_const_p != ssa_edge2->def->gvn_val_const_p
            || ssa_edge1->def->gvn_val != ssa_edge2->def->gvn_val
            /* we can not be sure what definition we use in multi-output insn: */
            || multi_out_insn_p (ssa_edge1->def->insn) || multi_out_insn_p (ssa_edge2->def->insn)))
      return FALSE;
    if (insn1->ops[i].mode == MIR_OP_VAR_MEM && insn2->ops[i].mode == MIR_OP_VAR_MEM
        && (canonic_mem_type (insn1->ops[i].u.var_mem.type)
              != canonic_mem_type (insn2->ops[i].u.var_mem.type)
            || insn1->ops[i].u.var_mem.alias != insn2->ops[i].u.var_mem.alias
            || insn1->ops[i].u.var_mem.nonalias != insn2->ops[i].u.var_mem.nonalias))
      return FALSE;
  }
  return TRUE;
}

static htab_hash_t expr_hash (expr_t e, void *arg) {
  gen_ctx_t gen_ctx = arg;
  MIR_context_t ctx = gen_ctx->ctx;
  size_t i, nops;
  int out_p;
  ssa_edge_t ssa_edge;
  htab_hash_t h = (htab_hash_t) mir_hash_init (0x42);

  h = (htab_hash_t) mir_hash_step (h, (uint64_t) e->insn->code);
  nops = MIR_insn_nops (ctx, e->insn);
  for (i = 0; i < nops; i++) {
    MIR_insn_op_mode (ctx, e->insn, i, &out_p);
    if (out_p && e->insn->ops[i].mode != MIR_OP_VAR_MEM) continue;
    if (e->insn->ops[i].mode != MIR_OP_VAR && e->insn->ops[i].mode != MIR_OP_VAR_MEM)
      h = MIR_op_hash_step (ctx, h, e->insn->ops[i]);
    if ((ssa_edge = e->insn->ops[i].data) != NULL) {
      h = (htab_hash_t) mir_hash_step (h, (uint64_t) ssa_edge->def->gvn_val_const_p);
      h = (htab_hash_t) mir_hash_step (h, (uint64_t) ssa_edge->def->gvn_val);
      if (e->insn->ops[i].mode == MIR_OP_VAR_MEM) {
        gen_assert (e->insn->ops[i].u.var_mem.disp == 0);
        h = (htab_hash_t) mir_hash_step (h, (uint64_t) canonic_mem_type (
                                              e->insn->ops[i].u.var_mem.type));
        h = (htab_hash_t) mir_hash_step (h, (uint64_t) e->insn->ops[i].u.var_mem.alias);
        h = (htab_hash_t) mir_hash_step (h, (uint64_t) e->insn->ops[i].u.var_mem.nonalias);
      }
    }
  }
  return (htab_hash_t) mir_hash_finish (h);
}

static int find_expr (gen_ctx_t gen_ctx, MIR_insn_t insn, expr_t *e) {
  struct expr es;

  es.insn = insn;
  return HTAB_DO (expr_t, expr_tab, &es, HTAB_FIND, *e);
}

static void insert_expr (gen_ctx_t gen_ctx, expr_t e) {
  expr_t MIR_UNUSED e2;

  gen_assert (!find_expr (gen_ctx, e->insn, &e2));
  HTAB_DO (expr_t, expr_tab, e, HTAB_INSERT, e);
}

static void replace_expr (gen_ctx_t gen_ctx, expr_t e) {
  expr_t MIR_UNUSED e2;

  gen_assert (find_expr (gen_ctx, e->insn, &e2));
  HTAB_DO (expr_t, expr_tab, e, HTAB_REPLACE, e);
}

static expr_t add_expr (gen_ctx_t gen_ctx, MIR_insn_t insn, int replace_p) {
  expr_t e = gen_malloc (gen_ctx, sizeof (struct expr));

  /* can not be calls, rets, stores */
  gen_assert (!MIR_call_code_p (insn->code) && insn->code != MIR_RET && insn->code != MIR_JRET
              && (!move_code_p (insn->code) || insn->ops[0].mode != MIR_OP_VAR_MEM));
  e->insn = insn;
  e->num = ((bb_insn_t) insn->data)->index;
  e->temp_reg = MIR_NON_VAR;
  VARR_PUSH (expr_t, exprs, e);
  if (replace_p)
    replace_expr (gen_ctx, e);
  else
    insert_expr (gen_ctx, e);
  return e;
}

static int mem_expr_eq (mem_expr_t e1, mem_expr_t e2, void *arg MIR_UNUSED) {
  MIR_insn_t st1 = e1->insn, st2 = e2->insn;
  MIR_op_t *op_ref1 = &st1->ops[0], *op_ref2 = &st2->ops[0];
  ssa_edge_t ssa_edge1, ssa_edge2;

  gen_assert (move_code_p (st1->code) && move_code_p (st2->code));
  if (op_ref1->mode != MIR_OP_VAR_MEM) op_ref1 = &st1->ops[1];
  if (op_ref2->mode != MIR_OP_VAR_MEM) op_ref2 = &st2->ops[1];
  gen_assert (op_ref1->mode == MIR_OP_VAR_MEM && op_ref2->mode == MIR_OP_VAR_MEM);
  ssa_edge1 = op_ref1->data;
  ssa_edge2 = op_ref2->data;
  return (ssa_edge1 != NULL && ssa_edge2 != NULL
          && ssa_edge1->def->gvn_val_const_p == ssa_edge2->def->gvn_val_const_p
          && ssa_edge1->def->gvn_val == ssa_edge2->def->gvn_val
          && canonic_mem_type (op_ref1->u.var_mem.type)
               == canonic_mem_type (op_ref2->u.var_mem.type)
          && op_ref1->u.var_mem.alias == op_ref2->u.var_mem.alias
          && op_ref1->u.var_mem.nonalias == op_ref2->u.var_mem.nonalias);
}

static htab_hash_t mem_expr_hash (mem_expr_t e, void *arg MIR_UNUSED) {
  MIR_insn_t st = e->insn;
  MIR_op_t *op_ref;
  ssa_edge_t ssa_edge;
  htab_hash_t h = (htab_hash_t) mir_hash_init (0x23);

  gen_assert (move_code_p (st->code));
  op_ref = st->ops[0].mode == MIR_OP_VAR_MEM ? &st->ops[0] : &st->ops[1];
  gen_assert (op_ref->mode == MIR_OP_VAR_MEM);
  if ((ssa_edge = op_ref->data) != NULL) {
    h = (htab_hash_t) mir_hash_step (h, (uint64_t) ssa_edge->def->gvn_val_const_p);
    h = (htab_hash_t) mir_hash_step (h, (uint64_t) ssa_edge->def->gvn_val);
  }
  h = (htab_hash_t) mir_hash_step (h, (uint64_t) canonic_mem_type (op_ref->u.var_mem.type));
  h = (htab_hash_t) mir_hash_step (h, (uint64_t) op_ref->u.var_mem.alias);
  h = (htab_hash_t) mir_hash_step (h, (uint64_t) op_ref->u.var_mem.nonalias);
  return (htab_hash_t) mir_hash_finish (h);
}

static mem_expr_t find_mem_expr (gen_ctx_t gen_ctx, MIR_insn_t mem_insn) {
  mem_expr_t tab_e, e;

  gen_assert (
    move_code_p (mem_insn->code)
    && (mem_insn->ops[0].mode == MIR_OP_VAR_MEM || mem_insn->ops[1].mode == MIR_OP_VAR_MEM));
  e = VARR_GET (mem_expr_t, mem_exprs, ((bb_insn_t) mem_insn->data)->mem_index);
  if (HTAB_DO (mem_expr_t, mem_expr_tab, e, HTAB_FIND, tab_e)) return tab_e;
  return NULL;
}

static mem_expr_t add_mem_insn (gen_ctx_t gen_ctx, MIR_insn_t mem_insn) {
  bb_insn_t bb_insn = mem_insn->data;
  mem_expr_t tab_e, e;

  gen_assert (
    move_code_p (mem_insn->code)
    && (mem_insn->ops[0].mode == MIR_OP_VAR_MEM || mem_insn->ops[1].mode == MIR_OP_VAR_MEM));
  e = VARR_GET (mem_expr_t, mem_exprs, bb_insn->mem_index);
  e->next = NULL;
  if (HTAB_DO (mem_expr_t, mem_expr_tab, e, HTAB_FIND, tab_e)) e->next = tab_e;
  HTAB_DO (mem_expr_t, mem_expr_tab, e, HTAB_REPLACE, tab_e);
  return e;
}

static MIR_type_t mode2type (MIR_op_mode_t mode) {
  return (mode == MIR_OP_FLOAT     ? MIR_T_F
          : mode == MIR_OP_DOUBLE  ? MIR_T_D
          : mode == MIR_OP_LDOUBLE ? MIR_T_LD
                                   : MIR_T_I64);
}

static MIR_op_mode_t type2mode (MIR_type_t type) {
  return (type == MIR_T_F    ? MIR_OP_FLOAT
          : type == MIR_T_D  ? MIR_OP_DOUBLE
          : type == MIR_T_LD ? MIR_OP_LDOUBLE
                             : MIR_OP_INT);
}

static MIR_reg_t get_expr_temp_reg (gen_ctx_t gen_ctx, MIR_insn_t insn, MIR_reg_t *temp_reg) {
  int out_p;
  MIR_op_mode_t mode;

  if (*temp_reg != MIR_NON_VAR) return *temp_reg;
  mode = MIR_insn_op_mode (gen_ctx->ctx, insn, 0, &out_p);
  *temp_reg = gen_new_temp_reg (gen_ctx, mode2type (mode), curr_func_item->u.func);
  return *temp_reg;
}

static int fixed_place_insn_p (MIR_insn_t insn) {
  return (insn->code == MIR_RET || insn->code == MIR_JRET || insn->code == MIR_SWITCH
          || insn->code == MIR_LABEL || MIR_call_code_p (insn->code) || insn->code == MIR_ALLOCA
          || insn->code == MIR_BSTART || insn->code == MIR_BEND || insn->code == MIR_VA_START
          || insn->code == MIR_VA_ARG || insn->code == MIR_VA_BLOCK_ARG
          || insn->code == MIR_VA_END || MIR_atomic_code_p (insn->code));
}

static int gvn_insn_p (MIR_insn_t insn) { return !fixed_place_insn_p (insn); }

#if !MIR_NO_GEN_DEBUG
static void print_expr (gen_ctx_t gen_ctx, expr_t e, const char *title) {
  MIR_context_t ctx = gen_ctx->ctx;
  size_t nops;

  fprintf (debug_file, "  %s %3lu: ", title, (unsigned long) e->num);
  fprintf (debug_file, "%s _", MIR_insn_name (ctx, e->insn->code));
  nops = MIR_insn_nops (ctx, e->insn);
  for (size_t j = 1; j < nops; j++) {
    fprintf (debug_file, ", ");
    MIR_output_op (ctx, debug_file, e->insn->ops[j], curr_func_item->u.func);
  }
  fprintf (debug_file, "\n");
}
#endif

static int add_sub_const_insn_p (gen_ctx_t gen_ctx, MIR_insn_t insn, int64_t *val) {
  ssa_edge_t ssa_edge;
  bb_insn_t def_bb_insn;
  // ??? , minimal gvn->val
  if (insn->code != MIR_ADD && insn->code != MIR_SUB && insn->code != MIR_ADDS
      && insn->code != MIR_SUBS)
    return FALSE;
  if ((ssa_edge = insn->ops[2].data) == NULL || !(def_bb_insn = ssa_edge->def)->gvn_val_const_p)
    return FALSE;
  MIR_func_t func = curr_func_item->u.func;
  if (insn->ops[1].mode == MIR_OP_VAR
      && gen_tied_var_p (gen_ctx, insn->ops[1].u.var))
    return FALSE;
  *val = insn->code == MIR_SUB || insn->code == MIR_SUBS ? -def_bb_insn->gvn_val
                                                         : def_bb_insn->gvn_val;
  return TRUE;
}

/* Walk back through a chain of register moves to the insn that really defines
   the value.  The chain can be *cyclic*: conventional SSA inserts copies on
   predecessor edges, so a phi web can yield r1 = r2; r2 = r1.  Following that
   naively never terminates -- it hung codegen of several SQLite functions
   (parseModifier, valueFromExpr, ...) for hours.  Detect a cycle with Floyd's
   two-pointer walk (O(1) extra memory, no arbitrary iteration cap) and stop:
   returning a move insn simply means the caller finds nothing to fold, which
   is always safe. */
static MIR_insn_t skip_moves (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  ssa_edge_t se;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t slow = insn;
  int advance_slow_p = FALSE;

  while (insn->code == MIR_MOV && insn->ops[1].mode == MIR_OP_VAR) {
    if ((se = insn->ops[1].data) == NULL || gen_tied_var_p (gen_ctx, insn->ops[1].u.var))
      return insn;
    insn = se->def->insn;
    if (advance_slow_p) { /* slow advances one step per two fast steps */
      ssa_edge_t slow_se;
      if (slow->code != MIR_MOV || slow->ops[1].mode != MIR_OP_VAR
          || (slow_se = slow->ops[1].data) == NULL)
        break; /* slow hit the end: no cycle on this path */
      slow = slow_se->def->insn;
    }
    advance_slow_p = !advance_slow_p;
    if (insn == slow) return insn; /* cycle */
  }
  return insn;
}

static void print_bb_insn_value (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  MIR_context_t ctx = gen_ctx->ctx;

  DEBUG (2, {
    fprintf (debug_file, "%s%s=%lld for insn %lu:",
             !bb_insn->alloca_flag                               ? ""
             : bb_insn->alloca_flag & (MAY_ALLOCA | MUST_ALLOCA) ? "may/must alloca "
             : bb_insn->alloca_flag & MAY_ALLOCA                 ? "may alloca"
                                                                 : "must alloca",
             bb_insn->gvn_val_const_p ? "const val" : "val", (long long) bb_insn->gvn_val,
             (unsigned long) bb_insn->index);
    MIR_output_insn (ctx, debug_file, bb_insn->insn, curr_func_item->u.func, TRUE);
  });
}

static int get_gvn_op (MIR_insn_t insn, size_t nop, int64_t *val) {
  MIR_op_t *op_ref = &insn->ops[nop];
  ssa_edge_t ssa_edge;
  bb_insn_t def_bb_insn;

  if ((ssa_edge = op_ref->data) != NULL && (def_bb_insn = ssa_edge->def)->gvn_val_const_p) {
    *val = def_bb_insn->gvn_val;
    return TRUE;
  }
  return FALSE;
}

static int get_gvn_2ops (MIR_insn_t insn, int64_t *val1) { return get_gvn_op (insn, 1, val1); }

static int get_gvn_3ops (MIR_insn_t insn, int64_t *val1, int64_t *val2) {
  if (get_gvn_op (insn, 1, val1) && get_gvn_op (insn, 2, val2)) return TRUE;
  return FALSE;
}

static int get_gvn_2iops (MIR_insn_t insn, int64_t *p) {
  int64_t val;

  if (!get_gvn_2ops (insn, &val)) return FALSE;
  *p = val;
  return TRUE;
}

static int get_gvn_2isops (MIR_insn_t insn, int32_t *p) {
  int64_t val;

  if (!get_gvn_2ops (insn, &val)) return FALSE;
  *p = (int32_t) val;
  return TRUE;
}

static int MIR_UNUSED get_gvn_2usops (MIR_insn_t insn, uint32_t *p) {
  int64_t val;

  if (!get_gvn_2ops (insn, &val)) return FALSE;
  *p = (uint32_t) val;
  return TRUE;
}

static int get_gvn_3iops (MIR_insn_t insn, int64_t *p1, int64_t *p2) {
  int64_t val1, val2;

  if (!get_gvn_3ops (insn, &val1, &val2)) return FALSE;
  *p1 = val1;
  *p2 = val2;
  return TRUE;
}

static int get_gvn_3isops (MIR_insn_t insn, int32_t *p1, int32_t *p2) {
  int64_t val1, val2;

  if (!get_gvn_3ops (insn, &val1, &val2)) return FALSE;
  *p1 = (int32_t) val1;
  *p2 = (int32_t) val2;
  return TRUE;
}

static int get_gvn_3uops (MIR_insn_t insn, uint64_t *p1, uint64_t *p2) {
  int64_t val1, val2;

  if (!get_gvn_3ops (insn, &val1, &val2)) return FALSE;
  *p1 = val1;
  *p2 = val2;
  return TRUE;
}

static int get_gvn_3usops (MIR_insn_t insn, uint32_t *p1, uint32_t *p2) {
  int64_t val1, val2;

  if (!get_gvn_3ops (insn, &val1, &val2)) return FALSE;
  *p1 = (uint32_t) val1;
  *p2 = (uint32_t) val2;
  return TRUE;
}

#define GVN_EXT(tp)                                         \
  do {                                                      \
    int64_t p;                                              \
    if ((const_p = get_gvn_2iops (insn, &p))) val = (tp) p; \
  } while (0)

#define GVN_IOP2(op)                                      \
  do {                                                    \
    int64_t p;                                            \
    if ((const_p = get_gvn_2iops (insn, &p))) val = op p; \
  } while (0)

#define GVN_IOP2S(op)                                      \
  do {                                                     \
    int32_t p;                                             \
    if ((const_p = get_gvn_2isops (insn, &p))) val = op p; \
  } while (0)

#define GVN_IOP3(op)                                                \
  do {                                                              \
    int64_t p1, p2;                                                 \
    if ((const_p = get_gvn_3iops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_IOP3S(op)                                                \
  do {                                                               \
    int32_t p1, p2;                                                  \
    if ((const_p = get_gvn_3isops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_UOP3(op)                                                \
  do {                                                              \
    uint64_t p1, p2;                                                \
    if ((const_p = get_gvn_3uops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_UOP3S(op)                                                \
  do {                                                               \
    uint32_t p1, p2;                                                 \
    if ((const_p = get_gvn_3usops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_IOP30(op)                                          \
  do {                                                         \
    if (get_gvn_op (insn, 2, &val) && val != 0) GVN_IOP3 (op); \
  } while (0)

#define GVN_IOP3S0(op)                                          \
  do {                                                          \
    if (get_gvn_op (insn, 2, &val) && val != 0) GVN_IOP3S (op); \
  } while (0)

#define GVN_UOP30(op)                                          \
  do {                                                         \
    if (get_gvn_op (insn, 2, &val) && val != 0) GVN_UOP3 (op); \
  } while (0)

#define GVN_UOP3S0(op)                                          \
  do {                                                          \
    if (get_gvn_op (insn, 2, &val) && val != 0) GVN_UOP3S (op); \
  } while (0)

#define GVN_ICMP(op)                                                \
  do {                                                              \
    int64_t p1, p2;                                                 \
    if ((const_p = get_gvn_3iops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_ICMPS(op)                                                \
  do {                                                               \
    int32_t p1, p2;                                                  \
    if ((const_p = get_gvn_3isops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_UCMP(op)                                                \
  do {                                                              \
    uint64_t p1, p2;                                                \
    if ((const_p = get_gvn_3uops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

#define GVN_UCMPS(op)                                                \
  do {                                                               \
    uint32_t p1, p2;                                                 \
    if ((const_p = get_gvn_3usops (insn, &p1, &p2))) val = p1 op p2; \
  } while (0)

static int gvn_phi_val (bb_insn_t phi, int64_t *val) {
  MIR_insn_t phi_insn = phi->insn;
  bb_t bb = phi->bb;
  bb_insn_t def_bb_insn;
  edge_t e;
  size_t nop;
  ssa_edge_t se;
  int const_p = TRUE, same_p = TRUE;

  nop = 1;
  for (e = DLIST_HEAD (in_edge_t, bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e), nop++) {
    /* Update phi value: */
    gen_assert (nop < phi_insn->nops);
    if (same_p) {
      if ((se = phi_insn->ops[nop].data) == NULL || (def_bb_insn = se->def) == NULL) {
        same_p = FALSE;
      } else if (nop == 1) {
        const_p = def_bb_insn->gvn_val_const_p;
        *val = def_bb_insn->gvn_val;
      } else if (const_p != def_bb_insn->gvn_val_const_p || *val != def_bb_insn->gvn_val) {
        same_p = FALSE;
      }
    }
    if ((se = phi_insn->ops[nop].data) != NULL) {
      phi->alloca_flag = nop == 1 ? se->def->alloca_flag
                                  : ((phi->alloca_flag | se->def->alloca_flag) & MAY_ALLOCA)
                                      | (phi->alloca_flag & se->def->alloca_flag & MUST_ALLOCA);
    }
  }
  if (!same_p) *val = phi->index;
  return same_p && const_p;
}

static void remove_edge_phi_ops (gen_ctx_t gen_ctx, edge_t e) {
  size_t i, nop;
  edge_t e2;
  MIR_insn_t insn;
  ssa_edge_t se;

  for (nop = 1, e2 = DLIST_HEAD (in_edge_t, e->dst->in_edges); e2 != NULL && e2 != e;
       e2 = DLIST_NEXT (in_edge_t, e2), nop++);
  gen_assert (e2 != NULL);
  for (bb_insn_t bb_insn = DLIST_HEAD (bb_insn_t, e->dst->bb_insns); bb_insn != NULL;
       bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
    if ((insn = bb_insn->insn)->code == MIR_LABEL) continue;
    if (insn->code != MIR_PHI) break;
    if ((se = insn->ops[nop].data) != NULL) remove_ssa_edge (gen_ctx, se);
    for (i = nop; i + 1 < insn->nops; i++) {
      insn->ops[i] = insn->ops[i + 1];
      /* se can be null from some previously removed BB insn: */
      if ((se = insn->ops[i].data) != NULL) {
        gen_assert (se->use_op_num == i + 1);
        se->use_op_num = (uint32_t) i;
      }
    }
    insn->nops--;
  }
}

static void MIR_UNUSED remove_dest_phi_ops (gen_ctx_t gen_ctx, bb_t bb) {
  for (edge_t e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e))
    remove_edge_phi_ops (gen_ctx, e);
}

static void set_alloca_based_flag (bb_insn_t bb_insn, int must_p) {
  MIR_insn_t insn = bb_insn->insn;
  ssa_edge_t se;

  gen_assert (insn->nops >= 2);
  if (must_p) {
    if (((se = insn->ops[1].data) != NULL && (se->def->alloca_flag & MUST_ALLOCA))
        || (insn->nops == 3 && (se = insn->ops[2].data) != NULL
            && (se->def->alloca_flag & MUST_ALLOCA)))
      bb_insn->alloca_flag |= MUST_ALLOCA;
  }
  if (((se = insn->ops[1].data) != NULL && (se->def->alloca_flag & MAY_ALLOCA))
      || (insn->nops == 3 && (se = insn->ops[2].data) != NULL
          && (se->def->alloca_flag & MAY_ALLOCA)))
    bb_insn->alloca_flag |= MAY_ALLOCA;
}

static ssa_edge_t skip_move_ssa_edges (ssa_edge_t se, MIR_insn_t *def_insn) {
  for (;;) {
    gen_assert (se != NULL);
    *def_insn = se->def->insn;
    if (!move_p (*def_insn)) return se;
    se = (*def_insn)->ops[1].data;
  }
}

static MIR_insn_t get_def_disp (ssa_edge_t se, int64_t *disp) {
  MIR_insn_t def_insn;

  *disp = 0;
  for (;;) {
    se = skip_move_ssa_edges (se, &def_insn);
    if ((def_insn->code != MIR_ADD && def_insn->code != MIR_ADDS && def_insn->code != MIR_SUB
         && def_insn->code != MIR_SUBS)
        || (se = def_insn->ops[2].data) == NULL || !se->def->gvn_val_const_p)
      return def_insn;
    int add_p = def_insn->code == MIR_ADD || def_insn->code == MIR_ADDS;
    *disp += add_p ? se->def->gvn_val : -se->def->gvn_val;
    se = def_insn->ops[1].data; /* new base */
  }
}

static void new_mem_loc (gen_ctx_t gen_ctx, MIR_op_t *mem_op_ref, int flag) {
  /* zero loc is fixed: */
  int64_t disp;
  mem_attr_t mem_attr;

  if ((mem_op_ref->u.var_mem.nloc = (uint32_t) VARR_LENGTH (mem_attr_t, mem_attrs)) == 0)
    mem_op_ref->u.var_mem.nloc = 1;
  mem_attr.alloca_flag = flag;
  mem_attr.type = mem_op_ref->u.var_mem.type;
  mem_attr.alias = mem_op_ref->u.var_mem.alias;
  mem_attr.nonalias = mem_op_ref->u.var_mem.nonalias;
  mem_attr.disp_def_p = FALSE;
  mem_attr.disp = 0;
  mem_attr.def_insn = NULL;
  if ((flag & MUST_ALLOCA) != 0) {
    mem_attr.def_insn = get_def_disp (mem_op_ref->data, &disp);
    mem_attr.disp_def_p = TRUE;
    mem_attr.disp = disp;
  }
  if (VARR_LENGTH (mem_attr_t, mem_attrs) == 0) VARR_PUSH (mem_attr_t, mem_attrs, mem_attr);
  DEBUG (2, {
    fprintf (debug_file, "    new m%lu", (unsigned long) mem_op_ref->u.var_mem.nloc);
    if (mem_attr.def_insn != NULL)
      fprintf (debug_file, "(def_insn=%u)", ((bb_insn_t) mem_attr.def_insn->data)->index);
    if (mem_attr.disp_def_p) fprintf (debug_file, "(disp=%lld)", (long long) mem_attr.disp);
    if (flag)
      fprintf (debug_file, " is %s alloca based",
               flag & (MAY_ALLOCA | MUST_ALLOCA) ? "may/must"
               : flag & MAY_ALLOCA               ? "may"
                                                 : "must");
    fprintf (debug_file, "\n");
  });
  VARR_PUSH (mem_attr_t, mem_attrs, mem_attr);
}

static void update_mem_loc_alloca_flag (gen_ctx_t gen_ctx, size_t nloc, int flag) {
  int old_flag;
  mem_attr_t *mem_attr_ref;

  gen_assert (VARR_LENGTH (mem_attr_t, mem_attrs) > nloc);
  mem_attr_ref = &VARR_ADDR (mem_attr_t, mem_attrs)[nloc];
  old_flag = mem_attr_ref->alloca_flag;
  mem_attr_ref->alloca_flag = ((old_flag | flag) & MAY_ALLOCA) | (old_flag & flag & MUST_ALLOCA);
  DEBUG (2, {
    if (flag != old_flag) {
      fprintf (debug_file, "    m%lu ", (unsigned long) nloc);
      if (!flag)
        fprintf (debug_file, "is no more alloca based\n");
      else
        fprintf (debug_file, "becomes %s alloca based\n",
                 flag & (MAY_ALLOCA | MUST_ALLOCA) ? "may/must"
                 : flag & MAY_ALLOCA               ? "may"
                                                   : "must");
    }
  });
}

static long remove_bb (gen_ctx_t gen_ctx, bb_t bb) {
  MIR_insn_t insn;
  bb_insn_t bb_insn, next_bb_insn;
  long deleted_insns_num = 0;

  gen_assert (bb->index != 2);
  DEBUG (2, {
    fprintf (debug_file, "  BB%lu is unreachable and removed\n", (unsigned long) bb->index);
  });
  for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
    next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
    insn = bb_insn->insn;
    gen_delete_insn (gen_ctx, insn);
    deleted_insns_num++;
  }
  delete_bb (gen_ctx, bb);
  return deleted_insns_num;
}

static void mark_unreachable_bbs (gen_ctx_t gen_ctx) {
  bb_t bb = DLIST_EL (bb_t, curr_cfg->bbs, 2);

  if (bb == NULL) return;
  gen_assert (bb->index == 2);
  bitmap_clear (temp_bitmap);
  VARR_TRUNC (bb_t, worklist, 0);
  VARR_PUSH (bb_t, worklist, bb);
  bitmap_set_bit_p (temp_bitmap, bb->index);
  for (bb = DLIST_EL (bb_t, curr_cfg->bbs, 2); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    if (bb->reachable_p) {
      VARR_PUSH (bb_t, worklist, bb);
      bitmap_set_bit_p (temp_bitmap, bb->index);
    }
  while (VARR_LENGTH (bb_t, worklist) != 0) {
    bb = VARR_POP (bb_t, worklist);
    for (edge_t e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL;
         e = DLIST_NEXT (out_edge_t, e))
      if (bitmap_set_bit_p (temp_bitmap, e->dst->index)) VARR_PUSH (bb_t, worklist, e->dst);
  }
}

static long remove_unreachable_bbs (gen_ctx_t gen_ctx) {
  long deleted_insns_num = 0;
  bb_t next_bb;

  mark_unreachable_bbs (gen_ctx);
  for (bb_t bb = DLIST_EL (bb_t, curr_cfg->bbs, 2); bb != NULL; bb = next_bb) {
    next_bb = DLIST_NEXT (bb_t, bb);
    if (!bitmap_bit_p (temp_bitmap, bb->index)) deleted_insns_num += remove_bb (gen_ctx, bb);
  }
  return deleted_insns_num;
}

static void copy_gvn_info (bb_insn_t to, bb_insn_t from) {
  to->gvn_val_const_p = from->gvn_val_const_p;
  to->gvn_val = from->gvn_val;
  to->alloca_flag = from->alloca_flag;
}

static void remove_copy (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  ssa_edge_t se, last_se;
  bb_insn_t def;
  int def_op_num;

  gen_assert (move_p (insn) || (insn->code == MIR_PHI && insn->nops == 2));
  se = insn->ops[1].data;
  def = se->def;
  def_op_num = se->def_op_num;
  remove_ssa_edge (gen_ctx, se);
  if ((last_se = def->insn->ops[def_op_num].data) != NULL)
    while (last_se->next_use != NULL) last_se = last_se->next_use;
  change_ssa_edge_list_def (insn->ops[0].data, def, def_op_num, insn->ops[0].u.var,
                            insn->ops[1].u.var);
  if (last_se != NULL)
    last_se->next_use = insn->ops[0].data;
  else
    def->insn->ops[def_op_num].data = insn->ops[0].data;
  if (insn->ops[0].data != NULL) ((ssa_edge_t) insn->ops[0].data)->prev_use = last_se;
  insn->ops[0].data = NULL;
  DEBUG (2, {
    fprintf (debug_file, "    Remove copy %-5lu", (unsigned long) ((bb_insn_t) insn->data)->index);
    print_bb_insn (gen_ctx, insn->data, FALSE);
  });
  gen_delete_insn (gen_ctx, insn);
}

/* we are at curr bb from start, return true if can go to start avoiding dst */
static int reachable_without_visiting_bb_p (gen_ctx_t gen_ctx, bb_t curr, bb_t start,
                                            bb_t exclude) {
  if (curr == exclude || !bitmap_set_bit_p (temp_bitmap2, curr->index)) return FALSE;
  for (edge_t e = DLIST_HEAD (out_edge_t, curr->out_edges); e != NULL;
       e = DLIST_NEXT (out_edge_t, e))
    if (e->dst == start || reachable_without_visiting_bb_p (gen_ctx, e->dst, start, exclude))
      return TRUE;
  return FALSE;
}

static int cycle_without_bb_visit_p (gen_ctx_t gen_ctx, bb_t start, bb_t exclude) {
  bitmap_clear (temp_bitmap2);
  return reachable_without_visiting_bb_p (gen_ctx, start, start, exclude);
}

static mem_expr_t find_first_available_mem_expr (mem_expr_t list, bitmap_t available_mem,
                                                 int any_p) {
  for (mem_expr_t curr = list; curr != NULL; curr = curr->next)
    if (bitmap_bit_p (available_mem, ((bb_insn_t) curr->insn->data)->mem_index)
        && (any_p || curr->insn->ops[0].mode == MIR_OP_VAR_MEM))
      return curr;
  return NULL;
}

/* Memory displacement to prefer for memory address recalculation instead.  */
#ifndef TARGET_MAX_MEM_DISP
#define TARGET_MAX_MEM_DISP 127
#endif

#ifndef TARGET_MIN_MEM_DISP
#define TARGET_MIN_MEM_DISP -128
#endif

static void remove_unreachable_bb_edges (gen_ctx_t gen_ctx, bb_t bb, VARR (bb_t) * bbs) {
  bb_t dst;
  edge_t e, next_e;

  VARR_TRUNC (bb_t, bbs, 0);
  VARR_PUSH (bb_t, bbs, bb);
  while (VARR_LENGTH (bb_t, bbs) != 0) {
    bb = VARR_POP (bb_t, bbs);
    DEBUG (2, {
      fprintf (debug_file, "  Deleting output edges of unreachable bb%lu\n",
               (unsigned long) bb->index);
    });
    for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = next_e) {
      next_e = DLIST_NEXT (out_edge_t, e);
      remove_edge_phi_ops (gen_ctx, e);
      dst = e->dst;
      dst->flag = TRUE; /* to recalculate dst mem_av_in */
      delete_edge (gen_ctx, e);
      if (dst->index > 2 && DLIST_HEAD (in_edge_t, dst->in_edges) == NULL)
        VARR_PUSH (bb_t, bbs, dst);
    }
  }
}

static int gvn_op_nonnull_p (bb_t bb, MIR_insn_t insn, size_t op_idx);

static void gvn_modify (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_t bb;
  bb_insn_t bb_insn, mem_bb_insn, new_bb_insn, new_bb_insn2, next_bb_insn, expr_bb_insn;
  MIR_reg_t temp_reg;
  long gvn_insns_num = 0, ccp_insns_num = 0, deleted_branches_num = 0;
  bitmap_t curr_available_mem = temp_bitmap, removed_mem = temp_bitmap3;
  MIR_func_t func = curr_func_item->u.func;

  VARR_TRUNC (mem_attr_t, mem_attrs, 0);
  bitmap_clear (removed_mem);
  for (size_t i = 0; i < VARR_LENGTH (bb_t, worklist); i++)
    VARR_GET (bb_t, worklist, i)->flag = FALSE;
  while (VARR_LENGTH (bb_t, worklist) != 0) {
    bb = VARR_POP (bb_t, worklist);
    DEBUG (2, { fprintf (debug_file, "  BB%lu:\n", (unsigned long) bb->index); });
    if (bb->index > 2 && DLIST_HEAD (in_edge_t, bb->in_edges) == NULL) {
      /* Unreachable bb because of branch transformation: remove output edges
         recursively as it shorten phis in successors and this creates more opportunity for
         optimizations. But don't remove insns as their output can be used in unreachable loops
         (unreachable loops will be removed in jump optimization pass). */
      remove_unreachable_bb_edges (gen_ctx, bb, pending);
      continue;
    }
    /* Recalculate mem_avin and mem_av_out: */
    if (DLIST_HEAD (in_edge_t, bb->in_edges) != NULL && bb->flag
        && mem_av_con_func_n (gen_ctx, bb)) {
      DEBUG (2, { fprintf (debug_file, "   changed mem_avin\n"); });
      bitmap_and_compl (bb->in, bb->in, removed_mem);
      if (mem_av_trans_func (gen_ctx, bb)) {
        DEBUG (2, { fprintf (debug_file, "   changed mem_avout\n"); });
        for (edge_t e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL;
             e = DLIST_NEXT (out_edge_t, e))
          e->dst->flag = TRUE;
      }
    }
    bitmap_and_compl (curr_available_mem, bb->in, removed_mem);
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
      expr_t e, new_e;
      mem_expr_t prev_mem_expr, mem_expr;
      MIR_op_t op, add_ext_temp_op;
      int add_def_p, add_ext_p, const_p, cont_p;
      MIR_type_t type;
      MIR_insn_code_t move_code, ext_code;
      MIR_insn_t mem_insn, new_insn, new_insn2, def_insn, after, insn = bb_insn->insn;
      ssa_edge_t se, se2;
      bb_insn_t def_bb_insn, new_bb_copy_insn;
      int64_t val = 0, val2;

      next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
      if (insn->code == MIR_MOV
          && (insn->ops[1].mode == MIR_OP_INT || insn->ops[1].mode == MIR_OP_UINT)) {
        bb_insn->gvn_val_const_p = TRUE;
        bb_insn->gvn_val = insn->ops[1].u.i;
        print_bb_insn_value (gen_ctx, bb_insn);
        continue;
      }
      if (MIR_atomic_code_p (insn->code))
        clobber_mem_av_keep_const (gen_ctx, curr_available_mem);
      else if (MIR_call_code_p (insn->code))
        clobber_mem_av_for_call (gen_ctx, curr_available_mem, insn);
      if (!gvn_insn_p (insn)) continue;
      const_p = FALSE;
      switch (insn->code) {
      case MIR_PHI:
        const_p = gvn_phi_val (bb_insn, &val);
        if (const_p) break;
        /* A one-input phi is a copy -- unless its input is itself (a block
           only it reaches: x = phi (x)).  Removing that moves its uses
           onto the phi and then frees it. */
        if (insn->nops == 2 && insn->ops[0].mode == MIR_OP_VAR && insn->ops[1].mode == MIR_OP_VAR
            && !gen_tied_var_p (gen_ctx, insn->ops[0].u.var)
            && !gen_tied_var_p (gen_ctx, insn->ops[1].u.var)
            && ((ssa_edge_t) insn->ops[1].data)->def != bb_insn) {
          remove_copy (gen_ctx, insn);
          continue;
        }
        bb_insn->gvn_val_const_p = FALSE;
        bb_insn->gvn_val = val;
        print_bb_insn_value (gen_ctx, bb_insn);
        continue;
      case MIR_EXT8: GVN_EXT (int8_t); break;
      case MIR_EXT16: GVN_EXT (int16_t); break;
      case MIR_EXT32: GVN_EXT (int32_t); break;
      case MIR_UEXT8: GVN_EXT (uint8_t); break;
      case MIR_UEXT16: GVN_EXT (uint16_t); break;
      case MIR_UEXT32: GVN_EXT (uint32_t); break;

      case MIR_NEG: GVN_IOP2 (-); break;
      case MIR_NEGS: GVN_IOP2S (-); break;

      case MIR_MUL: GVN_IOP3 (*); break;
      case MIR_MULS: GVN_IOP3S (*); break;

      case MIR_MULO: GVN_IOP3 (*); break;
      case MIR_MULOS: GVN_IOP3S (*); break;
      case MIR_UMULO: GVN_UOP3 (*); break;
      case MIR_UMULOS: GVN_UOP3S (*); break;

      case MIR_DIV: GVN_IOP30 (/); break;
      case MIR_DIVS: GVN_IOP3S0 (/); break;
      case MIR_UDIV: GVN_UOP30 (/); break;
      case MIR_UDIVS: GVN_UOP3S0 (/); break;

      case MIR_MOD: GVN_IOP30 (%); break;
      case MIR_MODS: GVN_IOP3S0 (%); break;
      case MIR_UMOD: GVN_UOP30 (%); break;
      case MIR_UMODS:
        GVN_UOP3S0 (%);
        break;

        /* The following insn can be involved in addres calculation too: */
      case MIR_AND: GVN_IOP3 (&); goto set_alloca_flag;
      case MIR_ANDS: GVN_IOP3S (&); goto set_alloca_flag;
      case MIR_OR: GVN_IOP3 (|); goto set_alloca_flag;
      case MIR_ORS: GVN_IOP3S (|); goto set_alloca_flag;
      case MIR_XOR: GVN_IOP3 (^); goto set_alloca_flag;
      case MIR_XORS:
        GVN_IOP3S (^);
      set_alloca_flag:
        set_alloca_based_flag (bb_insn, FALSE);
        break;

      case MIR_LSH: GVN_IOP3 (<<); break;
      case MIR_LSHS: GVN_IOP3S (<<); break;
      case MIR_RSH: GVN_IOP3 (>>); break;
      case MIR_RSHS: GVN_IOP3S (>>); break;
      case MIR_URSH: GVN_UOP3 (>>); break;
      case MIR_URSHS: GVN_UOP3S (>>); break;

      case MIR_EQ: GVN_ICMP (==); break;
      case MIR_EQS: GVN_ICMPS (==); break;
      case MIR_NE: GVN_ICMP (!=); break;
      case MIR_NES: GVN_ICMPS (!=); break;

      case MIR_LT: GVN_ICMP (<); break;
      case MIR_LTS: GVN_ICMPS (<); break;
      case MIR_ULT: GVN_UCMP (<); break;
      case MIR_ULTS: GVN_UCMPS (<); break;
      case MIR_LE: GVN_ICMP (<=); break;
      case MIR_LES: GVN_ICMPS (<=); break;
      case MIR_ULE: GVN_UCMP (<=); break;
      case MIR_ULES: GVN_UCMPS (<=); break;
      case MIR_GT: GVN_ICMP (>); break;
      case MIR_GTS: GVN_ICMPS (>); break;
      case MIR_UGT: GVN_UCMP (>); break;
      case MIR_UGTS: GVN_UCMPS (>); break;
      case MIR_GE: GVN_ICMP (>=); break;
      case MIR_GES: GVN_ICMPS (>=); break;
      case MIR_UGE: GVN_UCMP (>=); break;
      case MIR_UGES:
        GVN_UCMPS (>=);
        break;
        /* special treatement for address canonization: */
      case MIR_ADD:
      case MIR_ADDO:
        set_alloca_based_flag (bb_insn, TRUE);
        GVN_IOP3 (+);
        if (!const_p) goto canon_expr;
        break;
      case MIR_ADDS:
      case MIR_ADDOS:
        set_alloca_based_flag (bb_insn, TRUE);
        GVN_IOP3S (+);
        if (!const_p) goto canon_expr;
        break;
      case MIR_SUB:
      case MIR_SUBO:
        set_alloca_based_flag (bb_insn, TRUE);
        GVN_IOP3 (-);
        if (!const_p) goto canon_expr;
        break;
      case MIR_SUBS:
      case MIR_SUBOS:
        set_alloca_based_flag (bb_insn, TRUE);
        GVN_IOP3S (-);
        if (!const_p) goto canon_expr;
        break;
      canon_expr:
        cont_p = TRUE;
        if ((insn->code == MIR_ADD || insn->code == MIR_ADDS) && (se = insn->ops[1].data) != NULL
            && se->def->gvn_val_const_p
            && ((se2 = insn->ops[2].data) == NULL || !se2->def->gvn_val_const_p)) {
          MIR_op_t temp = insn->ops[2];
          insn->ops[2] = insn->ops[1];
          insn->ops[1] = temp;
          se->use_op_num = 2;
          se2->use_op_num = 1;
          DEBUG (2, {
            fprintf (debug_file, "  exchange ops of insn");
            MIR_output_insn (ctx, debug_file, insn, func, TRUE);
          });
        }
        if (add_sub_const_insn_p (gen_ctx, insn, &val2) && (se = insn->ops[1].data) != NULL
            && (def_insn = skip_moves (gen_ctx, se->def->insn)) != NULL
            && add_sub_const_insn_p (gen_ctx, def_insn, &val)) {
          /* r1=r0+const; ... r2=r1+const2 =>
             temp = r0; r1=r0+const; ... r2=r1+const2;r2=temp+(const+const2): */
          temp_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
          op = _MIR_new_var_op (ctx, temp_reg);
          new_insn = MIR_new_insn (ctx, MIR_MOV, op, def_insn->ops[1]);
          new_insn->ops[1].data = NULL;
          gen_add_insn_before (gen_ctx, def_insn, new_insn);
          new_bb_copy_insn = new_insn->data;
          se = def_insn->ops[1].data;
          def_bb_insn = se->def; /* ops[1] def */
          add_ssa_edge (gen_ctx, def_bb_insn, se->def_op_num, new_bb_copy_insn, 1);
          copy_gvn_info (new_bb_copy_insn, def_bb_insn);
          DEBUG (2, {
            fprintf (debug_file, "  adding insn ");
            MIR_output_insn (ctx, debug_file, new_insn, func, FALSE);
            fprintf (debug_file, "  before def insn ");
            MIR_output_insn (ctx, debug_file, def_insn, func, TRUE);
          });
          print_bb_insn_value (gen_ctx, new_bb_copy_insn);
          new_insn2 = NULL;
          if (insn->code == MIR_ADDS || insn->code == MIR_SUBS) {
            if ((uint32_t) val + (uint32_t) val2 == 0) {
              new_insn = MIR_new_insn (ctx, MIR_MOV, insn->ops[0], op);
            } else {
              temp_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
              new_insn
                = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, temp_reg),
                                MIR_new_int_op (ctx, (int32_t) ((uint32_t) val + (uint32_t) val2)));
              new_insn2
                = MIR_new_insn (ctx, MIR_ADDS, insn->ops[0], op, _MIR_new_var_op (ctx, temp_reg));
            }
          } else {
            if ((uint64_t) val + (uint64_t) val2 == 0) {
              new_insn = MIR_new_insn (ctx, MIR_MOV, insn->ops[0], op);
            } else {
              temp_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
              new_insn
                = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, temp_reg),
                                MIR_new_int_op (ctx, (int64_t) ((uint64_t) val + (uint64_t) val2)));
              new_insn2
                = MIR_new_insn (ctx, MIR_ADD, insn->ops[0], op, _MIR_new_var_op (ctx, temp_reg));
            }
          }
          new_bb_insn2 = NULL;
          if (new_insn2 != NULL) {
            gen_add_insn_after (gen_ctx, insn, new_insn2);
            new_bb_insn2 = new_insn2->data;
          }
          gen_add_insn_after (gen_ctx, insn, new_insn);
          new_bb_insn = new_insn->data;
          if (new_insn2 != NULL) {
            new_bb_insn->gvn_val_const_p = TRUE;
            new_bb_insn->gvn_val = new_insn->ops[1].u.i;
            add_ssa_edge (gen_ctx, new_bb_insn, 0, new_bb_insn2, 2);
          }
          redirect_def (gen_ctx, insn, (new_insn2 != NULL ? new_insn2 : new_insn), FALSE);
          add_ssa_edge (gen_ctx, new_bb_copy_insn, 0,
                        (new_insn2 != NULL ? new_bb_insn2 : new_bb_insn), 1);
          DEBUG (2, {
            fprintf (debug_file, "  adding insn after:");
            MIR_output_insn (ctx, debug_file, new_insn, func, TRUE);
            if (new_insn2 != NULL) {
              fprintf (debug_file, "  adding 2nd insn after:");
              MIR_output_insn (ctx, debug_file, new_insn2, func, TRUE);
            }
          });
          if (new_insn2 != NULL) { /* start with modified add */
            next_bb_insn = new_bb_insn;
            continue;
          }
          set_alloca_based_flag (new_bb_copy_insn, TRUE);
          cont_p = new_insn->code != MIR_MOV || new_insn->ops[1].mode != MIR_OP_VAR;
          if (!cont_p) set_alloca_based_flag (new_bb_insn, TRUE);
          insn = new_insn; /* to consider new insn next */
          bb_insn = new_bb_insn;
          next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
        }
        if (cont_p) break;
        /* fall through */
      case MIR_MOV:
      case MIR_FMOV:
      case MIR_DMOV:
      case MIR_LDMOV:
        if (insn->ops[0].mode == MIR_OP_VAR_MEM) { /* store */
          if (optimize_level < 3) continue;
          if ((se = insn->ops[1].data) != NULL && se->def->alloca_flag) full_escape_p = TRUE;
          se = insn->ops[0].data; /* address def actually */
          mem_expr = find_mem_expr (gen_ctx, insn);
          prev_mem_expr = find_first_available_mem_expr (mem_expr, curr_available_mem, FALSE);
          /* If we can reach prev available store bb from itself w/o going through given bb then
             it means it can be stores with different addresses and we just have the same
             memory only for the last store and can not make dead store in prev expr bb.  It
             is also not worth to reuse stored value as it will create a move from some loop
             containing prev expr bb and not containing given bb.  Make new memory for such
             case.  */
          int new_mem_p
            = (prev_mem_expr != NULL
               && cycle_without_bb_visit_p (gen_ctx, ((bb_insn_t) prev_mem_expr->insn->data)->bb,
                                            bb));
          prev_mem_expr = find_first_available_mem_expr (mem_expr, curr_available_mem, TRUE);
          def_bb_insn = ((ssa_edge_t) insn->ops[1].data)->def;
          if (new_mem_p || prev_mem_expr == NULL) {
            new_mem_loc (gen_ctx, &insn->ops[0], se->def->alloca_flag);
          } else if (prev_mem_expr->insn->ops[0].mode
                     == MIR_OP_VAR_MEM) { /* mem = x; ... ; mem=y */
            insn->ops[0].u.var_mem.nloc = prev_mem_expr->insn->ops[0].u.var_mem.nloc;
            update_mem_loc_alloca_flag (gen_ctx, insn->ops[0].u.var_mem.nloc, se->def->alloca_flag);
          } else { /* x = mem; ...; mem = y */
            gen_assert (prev_mem_expr->insn->ops[1].mode == MIR_OP_VAR_MEM);
            insn->ops[0].u.var_mem.nloc = prev_mem_expr->insn->ops[1].u.var_mem.nloc;
            update_mem_loc_alloca_flag (gen_ctx, insn->ops[0].u.var_mem.nloc, se->def->alloca_flag);
            bb_insn_t prev_bb_insn = prev_mem_expr->insn->data;
            if (def_bb_insn->gvn_val_const_p == prev_bb_insn->gvn_val_const_p
                && def_bb_insn->gvn_val == prev_bb_insn->gvn_val) { /* x == y: remove insn */
              gen_assert (def_bb_insn->alloca_flag == prev_bb_insn->alloca_flag);
              DEBUG (2, {
                fprintf (debug_file, "  deleting ");
                print_bb_insn (gen_ctx, insn->data, TRUE);
              });
              bitmap_clear_bit_p (curr_available_mem, bb_insn->mem_index);
              bitmap_set_bit_p (removed_mem, bb_insn->mem_index);
              ssa_delete_insn (gen_ctx, insn);
              continue;
            }
          }
          add_mem_insn (gen_ctx, insn);
          update_mem_availability (gen_ctx, curr_available_mem, bb_insn);
          copy_gvn_info (bb_insn, def_bb_insn);
          print_bb_insn_value (gen_ctx, bb_insn);
          continue;
        } else if (insn->ops[1].mode == MIR_OP_VAR_MEM) { /* load */
          if (optimize_level < 3) continue;
          if (insn->ops[0].data == NULL) continue;        /* dead load */
          se = insn->ops[1].data;                         /* address def actually */
          mem_expr = find_mem_expr (gen_ctx, insn);
          mem_expr = find_first_available_mem_expr (mem_expr, curr_available_mem, TRUE);
          if (mem_expr == NULL) {
            new_mem_loc (gen_ctx, &insn->ops[1], se->def->alloca_flag);
            add_mem_insn (gen_ctx, insn);
          } else {
            MIR_op_t *op_ref;
            mem_insn = mem_expr->insn;
            op_ref
              = mem_insn->ops[0].mode == MIR_OP_VAR_MEM ? &mem_insn->ops[0] : &mem_insn->ops[1];
            insn->ops[1].u.var_mem.nloc = op_ref->u.var_mem.nloc;
            update_mem_loc_alloca_flag (gen_ctx, op_ref->u.var_mem.nloc, se->def->alloca_flag);
            if (!bitmap_bit_p (curr_available_mem, (mem_bb_insn = mem_insn->data)->mem_index)
                /* last available load can become dead: */
                || (mem_insn->ops[1].mode == MIR_OP_VAR_MEM && mem_insn->ops[0].data == NULL)) {
              add_mem_insn (gen_ctx, insn);
            } else { /* (mem=x|x=mem); ...; r=mem => (mem=x|x=mem); t=x; ...; r=t */
              /* When forwarding from a store of an integer type narrower than
                 64 bits, the loaded value is the stored register *extended*
                 from the memory type, not the raw stored register: materialize
                 the temp with the corresponding extension insn (issue #423 /
                 MIR #432).  Load-load forwarding keeps the previous load result
                 (already extended). */
              MIR_insn_code_t temp_code = insn->code;
              if (op_ref == &mem_insn->ops[0] && insn->code == MIR_MOV) {
                switch (op_ref->u.var_mem.type) {
                case MIR_T_I8: temp_code = MIR_EXT8; break;
                case MIR_T_U8: temp_code = MIR_UEXT8; break;
                case MIR_T_I16: temp_code = MIR_EXT16; break;
                case MIR_T_U16: temp_code = MIR_UEXT16; break;
                case MIR_T_I32: temp_code = MIR_EXT32; break;
                case MIR_T_U32: temp_code = MIR_UEXT32; break;
                default: break;
                }
              }
              temp_reg = mem_expr->temp_reg;
              add_def_p = temp_reg == MIR_NON_VAR;
              if (add_def_p) {
                mem_expr->temp_reg = temp_reg
                  = get_expr_temp_reg (gen_ctx, mem_expr->insn, &mem_expr->temp_reg);
                new_insn = MIR_new_insn (ctx, temp_code, _MIR_new_var_op (ctx, temp_reg),
                                         op_ref == &mem_insn->ops[0] ? mem_insn->ops[1]
                                                                     : mem_insn->ops[0]);
                new_insn->ops[1].data = NULL; /* remove ssa edge taken from load/store op */
                gen_add_insn_after (gen_ctx, mem_insn, new_insn);
                new_bb_insn = new_insn->data;
                if (temp_code == insn->code) /* an extended value is a new value: */
                  copy_gvn_info (new_bb_insn, mem_bb_insn); /* otherwise keep its fresh one */
                se = op_ref == &mem_insn->ops[0] ? mem_insn->ops[1].data : mem_insn->ops[0].data;
                add_ssa_edge (gen_ctx, se->def, se->def_op_num, new_bb_insn, 1);
                DEBUG (2, {
                  fprintf (debug_file, "  adding insn ");
                  MIR_output_insn (ctx, debug_file, new_insn, func, FALSE);
                  fprintf (debug_file, "  after def insn ");
                  MIR_output_insn (ctx, debug_file, mem_insn, func, TRUE);
                });
              }
              bitmap_clear_bit_p (curr_available_mem, bb_insn->mem_index);
              bitmap_set_bit_p (removed_mem, bb_insn->mem_index);
              remove_ssa_edge (gen_ctx, (ssa_edge_t) insn->ops[1].data);
              insn->ops[1] = _MIR_new_var_op (ctx, temp_reg); /* changing mem */
              def_insn = DLIST_NEXT (MIR_insn_t, mem_insn);
              add_ssa_edge (gen_ctx, def_insn->data, 0, bb_insn, 1);
              copy_gvn_info (bb_insn, (bb_insn_t) def_insn->data);
              print_bb_insn_value (gen_ctx, bb_insn);
              gvn_insns_num++;
              DEBUG (2, {
                fprintf (debug_file, "  changing curr insn to ");
                MIR_output_insn (ctx, debug_file, insn, func, TRUE);
              });
              continue;
            }
          }
          update_mem_availability (gen_ctx, curr_available_mem, bb_insn);
        } else if (move_p (insn) && (se = insn->ops[1].data) != NULL && !fake_insn_p (se->def)
                   && se->def != bb_insn /* x = x in a block only it reaches (phi case) */
                   && (se = se->def->insn->ops[se->def_op_num].data) != NULL && se->next_use == NULL
                   && !gen_tied_var_p (gen_ctx, insn->ops[0].u.var)
                   && !gen_tied_var_p (gen_ctx, insn->ops[1].u.var)) {
          /* one source for definition: remove copy */
          gen_assert (se->use == bb_insn && se->use_op_num == 1);
          remove_copy (gen_ctx, insn);
          continue;
        }
        break;
      case MIR_BT:
      case MIR_BTS:
        const_p = get_gvn_op (insn, 1, &val);
        if (const_p && insn->code == MIR_BTS) val = (int32_t) val;
        if (!const_p && insn->code == MIR_BT && gvn_op_nonnull_p (bb, insn, 1)) {
          const_p = TRUE;
          val = 1;
        }
        break;
      case MIR_BF:
      case MIR_BFS:
        const_p = get_gvn_op (insn, 1, &val);
        if (const_p) {
          if (insn->code == MIR_BF)
            val = !val;
          else
            val = !(int32_t) val;
        } else if (insn->code == MIR_BF && gvn_op_nonnull_p (bb, insn, 1)) {
          const_p = TRUE;
          val = 0;
        }
        break;
      case MIR_BEQ:
        GVN_ICMP (==);
        if (!const_p
            && ((get_gvn_op (insn, 2, &val2) && val2 == 0 && gvn_op_nonnull_p (bb, insn, 1))
                || (get_gvn_op (insn, 1, &val2) && val2 == 0 && gvn_op_nonnull_p (bb, insn, 2)))) {
          const_p = TRUE;
          val = 0;
        }
        break;
      case MIR_BEQS: GVN_ICMPS (==); break;
      case MIR_BNE:
        GVN_ICMP (!=);
        if (!const_p
            && ((get_gvn_op (insn, 2, &val2) && val2 == 0 && gvn_op_nonnull_p (bb, insn, 1))
                || (get_gvn_op (insn, 1, &val2) && val2 == 0 && gvn_op_nonnull_p (bb, insn, 2)))) {
          const_p = TRUE;
          val = 1;
        }
        break;
      case MIR_BNES: GVN_ICMPS (!=); break;

      case MIR_BLT: GVN_ICMP (<); break;
      case MIR_BLTS: GVN_ICMPS (<); break;
      case MIR_UBLT: GVN_UCMP (<); break;
      case MIR_UBLTS: GVN_UCMPS (<); break;
      case MIR_BLE: GVN_ICMP (<=); break;
      case MIR_BLES: GVN_ICMPS (<=); break;
      case MIR_UBLE: GVN_UCMP (<=); break;
      case MIR_UBLES: GVN_UCMPS (<=); break;
      case MIR_BGT: GVN_ICMP (>); break;
      case MIR_BGTS: GVN_ICMPS (>); break;
      case MIR_UBGT: GVN_UCMP (>); break;
      case MIR_UBGTS: GVN_UCMPS (>); break;
      case MIR_BGE: GVN_ICMP (>=); break;
      case MIR_BGES: GVN_ICMPS (>=); break;
      case MIR_UBGE: GVN_UCMP (>=); break;
      case MIR_UBGES: GVN_UCMPS (>=); break;
      default: break;
      }
      if (const_p) {
        ccp_insns_num++;
        print_bb_insn_value (gen_ctx, bb_insn);
        if (MIR_any_branch_code_p (insn->code)) {
          gen_assert (insn->code != MIR_SWITCH);
          if (val == 0) {
            DEBUG (2, {
              fprintf (debug_file, "  removing branch insn ");
              MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
              fprintf (debug_file, "\n");
            });
            ssa_delete_insn (gen_ctx, insn);
            edge_t edge = DLIST_EL (out_edge_t, bb->out_edges, 1);
            remove_edge_phi_ops (gen_ctx, edge);
            edge->dst->flag = TRUE; /* to recalculate dst mem_av_in */
            delete_edge (gen_ctx, edge);
            deleted_branches_num++;
          } else {
            new_insn = MIR_new_insn (ctx, MIR_JMP, insn->ops[0]); /* label is always 0-th op */
            DEBUG (2, {
              fprintf (debug_file, "  changing branch insn ");
              MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, FALSE);
              fprintf (debug_file, " onto jump insn ");
              MIR_output_insn (ctx, debug_file, new_insn, curr_func_item->u.func, TRUE);
              fprintf (debug_file, "\n");
            });
            MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
            remove_insn_ssa_edges (gen_ctx, insn);
            MIR_remove_insn (ctx, curr_func_item, insn);
            new_insn->data = bb_insn;
            bb_insn->insn = new_insn;
            edge_t edge = DLIST_EL (out_edge_t, bb->out_edges, 0);
            remove_edge_phi_ops (gen_ctx, edge);
            edge->dst->flag = TRUE; /* to recalculate dst mem_av_in */
            delete_edge (gen_ctx, edge);
          }
        } else { /* x=... and x is const => x=...; x=const */
          new_insn = MIR_new_insn (ctx, MIR_MOV, insn->ops[0], MIR_new_int_op (ctx, val));
          after = insn->code == MIR_PHI ? get_last_bb_phi_insn (insn) : insn;
          gen_add_insn_after (gen_ctx, after, new_insn);
          new_bb_insn = new_insn->data;
          redirect_def (gen_ctx, insn, new_insn, FALSE);
          new_bb_insn->gvn_val_const_p = TRUE;
          new_bb_insn->gvn_val = val;
          gvn_insns_num++;
          DEBUG (2, {
            fprintf (debug_file, "  Adding insn after:");
            MIR_output_insn (ctx, debug_file, new_insn, func, TRUE);
          });
          print_bb_insn_value (gen_ctx, new_bb_insn);
        }
        continue;
      }
      if (MIR_any_branch_code_p (insn->code) || insn->code == MIR_PHI) continue;
      e = NULL;
      if (move_p (insn)) {
        def_bb_insn = ((ssa_edge_t) insn->ops[1].data)->def;
        copy_gvn_info (bb_insn, def_bb_insn);
      } else if (!MIR_overflow_insn_code_p (insn->code)) {
        /* r=e; ...; x=e => r=e; t=r; ...; x=e; x=t */
        if (!find_expr (gen_ctx, insn, &e)) {
          e = add_expr (gen_ctx, insn, FALSE);
          DEBUG (2, { print_expr (gen_ctx, e, "Adding"); });
        } else if (move_code_p (insn->code) && insn->ops[1].mode == MIR_OP_VAR_MEM
                   && !bitmap_bit_p (curr_available_mem, ((bb_insn_t) e->insn->data)->mem_index)) {
          e = add_expr (gen_ctx, insn, TRUE);
          DEBUG (2, { print_expr (gen_ctx, e, "Replacing"); });
        }
        bb_insn->gvn_val_const_p = FALSE;
        bb_insn->gvn_val = e->num;
        bb_insn->alloca_flag = ((bb_insn_t) e->insn->data)->alloca_flag;
      }
      print_bb_insn_value (gen_ctx, bb_insn);
      if (e == NULL || e->insn == insn || (imm_move_p (insn) && insn->ops[1].mode != MIR_OP_REF))
        continue;
      if (MIR_addr_code_p (insn->code)) {
        continue;
      } else if ((insn->code == MIR_ADD || insn->code == MIR_SUB)
                 && (se = insn->ops[0].data) != NULL && se->next_use == NULL
                 && se->use->insn->ops[se->use_op_num].mode == MIR_OP_VAR_MEM
                 && (((se2 = insn->ops[2].data) != NULL && imm_move_p (se2->def->insn))
                     || (insn->code == MIR_ADD && (se2 = insn->ops[1].data) != NULL
                         && imm_move_p (se2->def->insn)))) {
        /* Do not recalculate reg + const if it is only used in address: */
        int64_t disp = se2->def->insn->ops[1].u.i;
        if (insn->code == MIR_SUB) disp = -disp;
        if (TARGET_MIN_MEM_DISP <= disp && disp <= TARGET_MAX_MEM_DISP) continue;
      }
      expr_bb_insn = e->insn->data;
      if (bb->index != expr_bb_insn->bb->index
          && !bitmap_bit_p (bb->dom_in, expr_bb_insn->bb->index))
        continue;
      add_def_p = e->temp_reg == MIR_NON_VAR;
      temp_reg = get_expr_temp_reg (gen_ctx, e->insn, &e->temp_reg);
      op = _MIR_new_var_op (ctx, temp_reg);
      type = MIR_reg_type (ctx, temp_reg - MAX_HARD_REG, func);
#ifndef NDEBUG
      int out_p;
      MIR_insn_op_mode (ctx, insn, 0, &out_p); /* result here is always 0-th op */
      gen_assert (out_p);
#endif
      move_code = get_move_code (type);
      if (add_def_p) {
        gen_assert (e->insn->ops[0].mode == MIR_OP_VAR);
        new_insn = MIR_new_insn (ctx, move_code, op, _MIR_new_var_op (ctx, e->insn->ops[0].u.var));
        gen_add_insn_after (gen_ctx, e->insn, new_insn);
        new_bb_insn = new_insn->data;
        redirect_def (gen_ctx, e->insn, new_insn, TRUE);
        if (!find_expr (gen_ctx, new_insn, &new_e)) new_e = add_expr (gen_ctx, new_insn, FALSE);
        new_bb_insn->gvn_val_const_p = FALSE;
        new_bb_insn->gvn_val = e->num;
        new_bb_insn->alloca_flag = ((bb_insn_t) e->insn->data)->alloca_flag;
        DEBUG (2, {
          fprintf (debug_file, "  adding insn ");
          MIR_output_insn (ctx, debug_file, new_insn, func, FALSE);
          fprintf (debug_file, "  after def insn ");
          MIR_output_insn (ctx, debug_file, e->insn, func, TRUE);
        });
      }
      new_insn = MIR_new_insn (ctx, move_code, insn->ops[0], op);
      gen_add_insn_after (gen_ctx, insn, new_insn);
      new_bb_insn = new_insn->data;
      redirect_def (gen_ctx, insn, new_insn, FALSE);
      def_insn = DLIST_NEXT (MIR_insn_t, e->insn);
      add_ssa_edge (gen_ctx, def_insn->data, 0, new_insn->data, 1);
      if (!find_expr (gen_ctx, new_insn, &new_e)) new_e = add_expr (gen_ctx, new_insn, FALSE);
      new_bb_insn->gvn_val_const_p = FALSE;
      new_bb_insn->gvn_val = e->num;
      new_bb_insn->alloca_flag = ((bb_insn_t) e->insn->data)->alloca_flag;
      gvn_insns_num++;
      DEBUG (2, {
        fprintf (debug_file, "  adding insn ");
        MIR_output_insn (ctx, debug_file, new_insn, func, FALSE);
        fprintf (debug_file, "  after use insn ");
        MIR_output_insn (ctx, debug_file, insn, func, TRUE);
      });
    }
  }
  DEBUG (1, {
    fprintf (debug_file,
             "%5ld found GVN redundant insns, %ld ccp insns, %ld deleted "
             "branches\n",
             gvn_insns_num, ccp_insns_num, deleted_branches_num);
  });
}

/* True when a dominating null-check branch on DEF proves the value is
   non-null on every path reaching BB. */
static int ssa_def_dom_nonnull_p (bb_t bb, bb_insn_t def_bb_insn, int def_op_num) {
  int checked = 0;
  for (ssa_edge_t u = (ssa_edge_t) def_bb_insn->insn->ops[def_op_num].data;
       u != NULL && checked < 64; u = u->next_use, checked++) {
    bb_insn_t use_bb_insn = u->use;
    bb_t u_bb = use_bb_insn->bb;
    MIR_insn_t u_insn = use_bb_insn->insn;
    edge_t e0, e1, nonnull_edge, null_edge;
    int64_t zv;

    if (u_bb == bb || !bitmap_bit_p (bb->dom_in, u_bb->index)) continue;
    if (DLIST_TAIL (bb_insn_t, u_bb->bb_insns) != use_bb_insn) continue;
    e0 = DLIST_HEAD (out_edge_t, u_bb->out_edges);
    e1 = DLIST_TAIL (out_edge_t, u_bb->out_edges);
    if (e0 == NULL || e1 == NULL || e0 == e1 || DLIST_NEXT (out_edge_t, e0) != e1) continue;
    if (!e0->fall_through_p || e1->fall_through_p || e0->dst == e1->dst) continue;
    if (u_insn->code == MIR_BEQ && (u->use_op_num == 1 || u->use_op_num == 2)
        && get_gvn_op (u_insn, (size_t) (3 - u->use_op_num), &zv) && zv == 0) {
      nonnull_edge = e0;
      null_edge = e1;
    } else if (u_insn->code == MIR_BF && u->use_op_num == 1) {
      nonnull_edge = e0;
      null_edge = e1;
    } else if (u_insn->code == MIR_BNE && (u->use_op_num == 1 || u->use_op_num == 2)
               && get_gvn_op (u_insn, (size_t) (3 - u->use_op_num), &zv) && zv == 0) {
      nonnull_edge = e1;
      null_edge = e0;
    } else if (u_insn->code == MIR_BT && u->use_op_num == 1) {
      nonnull_edge = e1;
      null_edge = e0;
    } else {
      continue;
    }
    /* Path 1: nonnull_edge->dst has only one predecessor and dominates bb. */
    if (DLIST_HEAD (in_edge_t, nonnull_edge->dst->in_edges)
          == DLIST_TAIL (in_edge_t, nonnull_edge->dst->in_edges)
        && (nonnull_edge->dst == bb || bitmap_bit_p (bb->dom_in, nonnull_edge->dst->index)))
      return TRUE;
    /* Path 2: null_edge->dst goes directly to exit_bb (e.g. noreturn trap or
       early return), so no path from u_bb to bb can traverse null_edge. */
    {
      edge_t ne0 = DLIST_HEAD (out_edge_t, null_edge->dst->out_edges);
      if (ne0 != NULL && ne0 == DLIST_TAIL (out_edge_t, null_edge->dst->out_edges)
          && ne0->dst->index == 1)
        return TRUE;
    }
  }
  return FALSE;
}

/* True when INSN's operand OP_IDX is guaranteed non-null (derived from
   MIR_ALLOCA ± const, the address of a non-import local data/bss/func,
   or dominated by a prior null check on the same SSA value). */
static int gvn_op_nonnull_p (bb_t bb, MIR_insn_t insn, size_t op_idx) {
  MIR_op_t op = insn->ops[op_idx];
  if (op.mode == MIR_OP_REF)
    return op.u.ref != NULL && op.u.ref->item_type != MIR_import_item;
  if (op.mode != MIR_OP_VAR || op.data == NULL) return FALSE;
  ssa_edge_t se = (ssa_edge_t) op.data;
  if (ssa_addr_must_alloca_p (se)) return TRUE;
  for (int hops = 0; se != NULL && hops < 32; hops++) {
    MIR_insn_t di = se->def->insn;
    if (MIR_addr_code_p (di->code)) return TRUE;
    if (ssa_def_dom_nonnull_p (bb, se->def, se->def_op_num)) return TRUE;
    if (move_p (di)) {
      if (di->ops[1].mode == MIR_OP_REF)
        return di->ops[1].u.ref != NULL && di->ops[1].u.ref->item_type != MIR_import_item;
      if (di->ops[1].mode == MIR_OP_VAR && di->ops[1].data != NULL) {
        se = (ssa_edge_t) di->ops[1].data;
        continue;
      }
      return FALSE;
    }
    return FALSE;
  }
  return FALSE;
}

static void gvn (gen_ctx_t gen_ctx) {
  compute_full_escape (gen_ctx);
  calculate_memory_availability (gen_ctx);
  calculate_dominators (gen_ctx);
  VARR_TRUNC (bb_t, worklist, 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    VARR_PUSH (bb_t, worklist, bb);
  qsort (VARR_ADDR (bb_t, worklist), VARR_LENGTH (bb_t, worklist), sizeof (bb_t), post_cmp);
  gvn_modify (gen_ctx);
}

static void gvn_clear (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx); /* see the note in build_ssa on clear vs recreate */
  HTAB_DESTROY (expr_t, expr_tab);
  HTAB_CREATE (expr_t, expr_tab, alloc, 1024, expr_hash, expr_eq, gen_ctx);
  while (VARR_LENGTH (expr_t, exprs) != 0) gen_free (gen_ctx, VARR_POP (expr_t, exprs));
  HTAB_DESTROY (mem_expr_t, mem_expr_tab);
  HTAB_CREATE (mem_expr_t, mem_expr_tab, alloc, 512, mem_expr_hash, mem_expr_eq, gen_ctx);
  while (VARR_LENGTH (mem_expr_t, mem_exprs) != 0) gen_free (gen_ctx, VARR_POP (mem_expr_t, mem_exprs));
}

static void init_gvn (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_context_t ctx = gen_ctx->ctx;

  gen_ctx->gvn_ctx = gen_malloc (gen_ctx, sizeof (struct gvn_ctx));
  VARR_CREATE (expr_t, exprs, alloc, 512);
  HTAB_CREATE (expr_t, expr_tab, alloc, 1024, expr_hash, expr_eq, gen_ctx);
  temp_mem_insn
    = MIR_new_insn (ctx, MIR_MOV,
                    _MIR_new_var_mem_op (ctx, MIR_T_I64, 0, MIR_NON_VAR, MIR_NON_VAR, 0),
                    _MIR_new_var_op (ctx, 0));
  VARR_CREATE (mem_expr_t, mem_exprs, alloc, 256);
  HTAB_CREATE (mem_expr_t, mem_expr_tab, alloc, 512, mem_expr_hash, mem_expr_eq, gen_ctx);
  VARR_CREATE (insn_nop_pair_t, insn_nop_pairs, alloc, 16);
}

static void finish_gvn (gen_ctx_t gen_ctx) {
  VARR_DESTROY (expr_t, exprs);
  HTAB_DESTROY (expr_t, expr_tab);
  gen_free (gen_ctx, temp_mem_insn); /* ??? */
  VARR_DESTROY (mem_expr_t, mem_exprs);
  HTAB_DESTROY (mem_expr_t, mem_expr_tab);
  VARR_DESTROY (insn_nop_pair_t, insn_nop_pairs);
  gen_free (gen_ctx, gen_ctx->gvn_ctx);
  gen_ctx->gvn_ctx = NULL;
}

/* New page */

/* Dead store elimination */

#define mem_live_in in
#define mem_live_out out
#define mem_live_gen gen
#define mem_live_kill kill

static void mem_live_con_func_0 (bb_t bb) {
  if (bb->index != 1) bitmap_clear (bb->mem_live_in);
}

static int mem_live_con_func_n (gen_ctx_t gen_ctx MIR_UNUSED, bb_t bb) {
  edge_t e;
  int change_p = FALSE;

  for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e))
    change_p |= bitmap_ior (bb->mem_live_out, bb->mem_live_out, e->dst->mem_live_in);
  return change_p;
}

static int mem_live_trans_func (gen_ctx_t gen_ctx MIR_UNUSED, bb_t bb) {
  return bitmap_ior_and_compl (bb->mem_live_in, bb->mem_live_gen, bb->mem_live_out,
                               bb->mem_live_kill);
}

static void update_call_mem_live (gen_ctx_t gen_ctx, bitmap_t mem_live, MIR_insn_t call_insn) {
  gen_assert (MIR_call_code_p (call_insn->code));
  gen_assert (call_insn->ops[0].mode == MIR_OP_REF
              && call_insn->ops[0].u.ref->item_type == MIR_proto_item);
  if (full_escape_p || alloca_arg_p (gen_ctx, call_insn)) {
    bitmap_set_bit_range_p (mem_live, 1, VARR_LENGTH (mem_attr_t, mem_attrs));
  } else {
    mem_attr_t *mem_attr_addr = VARR_ADDR (mem_attr_t, mem_attrs);

    for (size_t i = 1; i < VARR_LENGTH (mem_attr_t, mem_attrs); i++)
      if (!mem_attr_addr[i].alloca_flag) bitmap_set_bit_p (mem_live, i);
  }
}

/* Atomics may touch any location; conservatively mark all mem live (like a call). */
static void update_atomic_mem_live (gen_ctx_t gen_ctx, bitmap_t mem_live) {
  bitmap_set_bit_range_p (mem_live, 1, VARR_LENGTH (mem_attr_t, mem_attrs));
}

static int alloca_mem_intersect_p (gen_ctx_t gen_ctx, uint32_t nloc1, MIR_type_t type1,
                                   uint32_t nloc2, MIR_type_t type2) {
  MIR_context_t ctx = gen_ctx->ctx;
  mem_attr_t *mem_attr_ref1 = &VARR_ADDR (mem_attr_t, mem_attrs)[nloc1];
  mem_attr_t *mem_attr_ref2 = &VARR_ADDR (mem_attr_t, mem_attrs)[nloc2];
  int64_t disp1, disp2, size1, size2;

  gen_assert (nloc1 != 0 && nloc2 != 0);
  if (!mem_attr_ref1->disp_def_p || !mem_attr_ref2->disp_def_p) return TRUE;
  if (mem_attr_ref1->def_insn == NULL || mem_attr_ref1->def_insn != mem_attr_ref2->def_insn)
    return TRUE;
  disp1 = mem_attr_ref1->disp;
  disp2 = mem_attr_ref2->disp;
  size1 = _MIR_type_size (ctx, type1);
  size2 = _MIR_type_size (ctx, type2);
  if (disp2 <= disp1 && disp1 < disp2 + size2) return TRUE;
  return disp1 <= disp2 && disp2 < disp1 + size1;
}

static void make_live_from_mem (gen_ctx_t gen_ctx, MIR_op_t *mem_ref, bitmap_t gen, bitmap_t kill,
                                int must_alloca_p) {
  mem_attr_t *mem_attr_addr = VARR_ADDR (mem_attr_t, mem_attrs);

  gen_assert (mem_ref->mode == MIR_OP_VAR_MEM);
  for (size_t i = 1; i < VARR_LENGTH (mem_attr_t, mem_attrs); i++) {
    if (!may_alias_p (gen_ctx, mem_ref->u.var_mem.alias, mem_attr_addr[i].alias,
                      mem_ref->u.var_mem.nonalias, mem_attr_addr[i].nonalias))
      continue;
    if (must_alloca_p && (mem_attr_addr[i].alloca_flag & MUST_ALLOCA)
        && !alloca_mem_intersect_p (gen_ctx, mem_ref->u.var_mem.nloc, mem_ref->u.var_mem.type,
                                    (uint32_t) i, mem_attr_addr[i].type))
      continue;
    /* all aliased but unintersected must alloca: */
    bitmap_set_bit_p (gen, i);
    if (kill != NULL) bitmap_clear_bit_p (kill, i);
  }
}

static MIR_insn_t initiate_bb_mem_live_info (gen_ctx_t gen_ctx, MIR_insn_t bb_tail_insn) {
  bb_t bb = get_insn_bb (gen_ctx, bb_tail_insn);
  MIR_insn_t insn;
  ssa_edge_t se;
  uint32_t nloc;

  for (insn = bb_tail_insn; insn != NULL && get_insn_bb (gen_ctx, insn) == bb;
       insn = DLIST_PREV (MIR_insn_t, insn)) {
    if (MIR_call_code_p (insn->code))
      update_call_mem_live (gen_ctx, bb->mem_live_gen, insn);
    else if (MIR_atomic_code_p (insn->code))
      update_atomic_mem_live (gen_ctx, bb->mem_live_gen);
    if (!move_code_p (insn->code)) continue;
    if (insn->ops[0].mode == MIR_OP_VAR_MEM) { /* store */
      if ((nloc = insn->ops[0].u.var_mem.nloc) != 0) {
        bitmap_clear_bit_p (bb->mem_live_gen, nloc);
        bitmap_set_bit_p (bb->mem_live_kill, nloc);
      }
    } else if (insn->ops[1].mode == MIR_OP_VAR_MEM) { /* load */
      if ((nloc = insn->ops[1].u.var_mem.nloc) != 0) {
        bitmap_set_bit_p (bb->mem_live_gen, nloc);
        bitmap_clear_bit_p (bb->mem_live_kill, nloc);
        se = insn->ops[1].data;
        make_live_from_mem (gen_ctx, &insn->ops[1], bb->mem_live_gen, bb->mem_live_kill,
                            se != NULL && (se->def->alloca_flag & MUST_ALLOCA));
      } else {
        bitmap_set_bit_range_p (bb->mem_live_gen, 1, VARR_LENGTH (mem_attr_t, mem_attrs));
      }
    }
  }
  return insn;
}

static void initiate_mem_live_info (gen_ctx_t gen_ctx) {
  bb_t exit_bb = DLIST_EL (bb_t, curr_cfg->bbs, 1);
  mem_attr_t *mem_attr_addr;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    gen_assert (bb->mem_live_in != NULL && bb->mem_live_out != NULL && bb->mem_live_gen != NULL
                && bb->mem_live_kill != NULL);
    bitmap_clear (bb->mem_live_in);
    bitmap_clear (bb->mem_live_out);
    bitmap_clear (bb->mem_live_gen);
    bitmap_clear (bb->mem_live_kill);
  }
  for (MIR_insn_t tail = DLIST_TAIL (MIR_insn_t, curr_func_item->u.func->insns); tail != NULL;)
    tail = initiate_bb_mem_live_info (gen_ctx, tail);
  mem_attr_addr = VARR_ADDR (mem_attr_t, mem_attrs);
  for (size_t i = 1; i < VARR_LENGTH (mem_attr_t, mem_attrs); i++) {
    if (mem_attr_addr[i].alloca_flag & MUST_ALLOCA) continue; /* skip alloca memory */
    bitmap_set_bit_p (exit_bb->mem_live_in, i);
    bitmap_set_bit_p (exit_bb->mem_live_out, i);
  }
}

#if !MIR_NO_GEN_DEBUG
static void print_mem_bb_live_info (gen_ctx_t gen_ctx, bb_t bb) {
  fprintf (debug_file, "BB %3lu:\n", (unsigned long) bb->index);
  output_bitmap (gen_ctx, "   Mem live in:", bb->mem_live_in, FALSE, NULL);
  output_bitmap (gen_ctx, "   Mem live out:", bb->mem_live_out, FALSE, NULL);
  output_bitmap (gen_ctx, "   Mem live gen:", bb->mem_live_gen, FALSE, NULL);
  output_bitmap (gen_ctx, "   Mem live kill:", bb->mem_live_kill, FALSE, NULL);
}
#endif

static void calculate_mem_live_info (gen_ctx_t gen_ctx) {
  initiate_mem_live_info (gen_ctx);
  solve_dataflow (gen_ctx, FALSE, mem_live_con_func_0, mem_live_con_func_n, mem_live_trans_func);
  DEBUG (2, {
    for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
      print_mem_bb_live_info (gen_ctx, bb);
  });
}

#if !MIR_NO_DBINFO
static void debug_note_dead_store (gen_ctx_t gen_ctx, MIR_insn_t insn);
#endif

static void dse (gen_ctx_t gen_ctx) {
  MIR_insn_t insn;
  uint32_t nloc;
  long dead_stores_num = 0;
  ssa_edge_t se;
  bb_insn_t bb_insn, prev_bb_insn;
  bitmap_t live = temp_bitmap;

  calculate_mem_live_info (gen_ctx);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bitmap_copy (live, bb->mem_live_out);
    for (bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = prev_bb_insn) {
      prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
      insn = bb_insn->insn;
      if (MIR_call_code_p (insn->code))
        update_call_mem_live (gen_ctx, live, insn);
      else if (MIR_atomic_code_p (insn->code))
        update_atomic_mem_live (gen_ctx, live);
      if (!move_code_p (insn->code)) continue;
      if (insn->ops[0].mode == MIR_OP_VAR_MEM) { /* store */
        if ((nloc = insn->ops[0].u.var_mem.nloc) != 0) {
          if (!bitmap_clear_bit_p (live, nloc)) {
            DEBUG (2, {
              fprintf (debug_file, "Removing dead store ");
              print_bb_insn (gen_ctx, bb_insn, FALSE);
            });
#if !MIR_NO_DBINFO
            debug_note_dead_store (gen_ctx, insn);
#endif
            ssa_delete_insn (gen_ctx, insn);
            dead_stores_num++;
          }
        }
      } else if (insn->ops[1].mode == MIR_OP_VAR_MEM) { /* load */
        if ((nloc = insn->ops[1].u.var_mem.nloc) != 0) {
          bitmap_set_bit_p (live, nloc);
          se = insn->ops[1].data;
          make_live_from_mem (gen_ctx, &insn->ops[1], live, NULL,
                              se != NULL && (se->def->alloca_flag & MUST_ALLOCA));
        } else {
          bitmap_set_bit_range_p (live, 1, VARR_LENGTH (mem_attr_t, mem_attrs));
        }
      }
    }
  }
  DEBUG (1, { fprintf (debug_file, "%5ld removed dead stores\n", dead_stores_num); });
}

#undef mem_live_in
#undef mem_live_out
#undef mem_live_gen
#undef mem_live_kill

/* New Page */

/* SSA dead code elimination */

static int reachable_bo_exists_p (bb_insn_t bb_insn) {
  for (; bb_insn != NULL; bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
    if (bb_insn->insn->code == MIR_BO || bb_insn->insn->code == MIR_UBO
        || bb_insn->insn->code == MIR_BNO || bb_insn->insn->code == MIR_UBNO)
      return TRUE;
    else if (bb_insn->insn->code != MIR_MOV && bb_insn->insn->code != MIR_EXT32
             && bb_insn->insn->code != MIR_UEXT32)
      break;
  return FALSE;
}

static int ssa_dead_insn_p (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  MIR_insn_t insn = bb_insn->insn;
  int op_num, output_exists_p = FALSE;
  MIR_reg_t var;
  insn_var_iterator_t iter;
  ssa_edge_t ssa_edge;

  /* check control insns with possible output: */
  if (MIR_call_code_p (insn->code) || MIR_atomic_code_p (insn->code) || insn->code == MIR_ALLOCA
      || insn->code == MIR_BSTART || insn->code == MIR_VA_START || insn->code == MIR_VA_ARG
      || (insn->nops > 0 && insn->ops[0].mode == MIR_OP_VAR
          && (insn->ops[0].u.var == FP_HARD_REG || insn->ops[0].u.var == SP_HARD_REG)))
    return FALSE;
  if (fake_insn_p (bb_insn)) return FALSE;
  FOREACH_OUT_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
    output_exists_p = TRUE;
    if (insn->ops[op_num].mode == MIR_OP_VAR_MEM || (ssa_edge = insn->ops[op_num].data) != NULL)
      return FALSE;
  }
  if (!MIR_overflow_insn_code_p (insn->code)
      || !reachable_bo_exists_p (DLIST_NEXT (bb_insn_t, bb_insn)))
    return output_exists_p;
  return FALSE;
}

static int ssa_delete_insn_if_dead_p (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  if (!ssa_dead_insn_p (gen_ctx, bb_insn)) return FALSE;
  DEBUG (2, {
    fprintf (debug_file, "  deleting now dead insn ");
    print_bb_insn (gen_ctx, bb_insn, FALSE);
  });
  ssa_delete_insn (gen_ctx, bb_insn->insn);
  return TRUE;
}

static void ssa_dead_code_elimination (gen_ctx_t gen_ctx) {
  MIR_insn_t insn;
  bb_insn_t bb_insn, def;
  int op_num;
  MIR_reg_t var;
  insn_var_iterator_t iter;
  ssa_edge_t ssa_edge;
  long dead_insns_num = 0;

  DEBUG (2, { fprintf (debug_file, "+++++++++++++Dead code elimination:\n"); });
  VARR_TRUNC (bb_insn_t, temp_bb_insns, 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
      if (ssa_dead_insn_p (gen_ctx, bb_insn)) VARR_PUSH (bb_insn_t, temp_bb_insns, bb_insn);
  while (VARR_LENGTH (bb_insn_t, temp_bb_insns) != 0) {
    bb_insn = VARR_POP (bb_insn_t, temp_bb_insns);
    insn = bb_insn->insn;
    DEBUG (2, {
      fprintf (debug_file, "  Removing dead insn %-5lu", (unsigned long) bb_insn->index);
      print_bb_insn (gen_ctx, bb_insn, FALSE);
    });
    FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
      if ((ssa_edge = insn->ops[op_num].data) == NULL) continue;
      def = ssa_edge->def;
      remove_ssa_edge (gen_ctx, ssa_edge);
      if (ssa_dead_insn_p (gen_ctx, def)) VARR_PUSH (bb_insn_t, temp_bb_insns, def);
    }
    gen_delete_insn (gen_ctx, insn);
    dead_insns_num++;
  }
  DEBUG (1, { fprintf (debug_file, "%5ld removed SSA dead insns\n", dead_insns_num); });
}

/* New Page */

/* Loop invariant motion */

static edge_t find_loop_entry_edge (bb_t loop_entry) {
  edge_t e, entry_e = NULL;
  bb_insn_t head, tail;

  for (e = DLIST_HEAD (in_edge_t, loop_entry->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e)) {
    if (e->back_edge_p) continue;
    if (entry_e != NULL) return NULL;
    entry_e = e;
  }
  if (entry_e == NULL) return NULL; /* unreachable loop */
  tail = DLIST_TAIL (bb_insn_t, entry_e->src->bb_insns);
  head = DLIST_HEAD (bb_insn_t, entry_e->dst->bb_insns);
  if (tail != NULL && head != NULL && DLIST_NEXT (MIR_insn_t, tail->insn) != head->insn)
    return NULL; /* not fall through */
  return entry_e;
}

static void create_preheader_from_edge (gen_ctx_t gen_ctx, edge_t e, loop_node_t loop) {
  bb_t new_bb = create_bb (gen_ctx, NULL), prev_bb;
  loop_node_t bb_loop_node = create_loop_node (gen_ctx, new_bb), parent = loop->parent;

  add_new_bb (gen_ctx, new_bb);
  DLIST_REMOVE (bb_t, curr_cfg->bbs, new_bb);
  DLIST_INSERT_BEFORE (bb_t, curr_cfg->bbs, e->dst, new_bb); /* insert before loop entry */
  gen_assert (parent != NULL);
  if ((prev_bb = DLIST_PREV (bb_t, e->dst)) != NULL && prev_bb->loop_node->parent == parent)
    DLIST_INSERT_AFTER (loop_node_t, parent->children, prev_bb->loop_node, bb_loop_node);
  else if (e->src->loop_node->parent == parent)
    DLIST_INSERT_AFTER (loop_node_t, parent->children, e->src->loop_node, bb_loop_node);
  else
    DLIST_APPEND (loop_node_t, parent->children, bb_loop_node);
  bb_loop_node->parent = parent;
  bb_loop_node->u.preheader_loop = loop;
  loop->u.preheader = bb_loop_node;
  create_edge (gen_ctx, e->src, new_bb, TRUE, FALSE); /* fall through should be the 1st edge */
  create_edge (gen_ctx, new_bb, e->dst, TRUE, FALSE);
  delete_edge (gen_ctx, e);
}

static void licm_add_loop_preheaders (gen_ctx_t gen_ctx, loop_node_t loop) {
  int subloop_p = FALSE;
  bb_insn_t bb_insn;
  edge_t e;

  for (loop_node_t node = DLIST_HEAD (loop_node_t, loop->children); node != NULL;
       node = DLIST_NEXT (loop_node_t, node))
    if (node->bb == NULL) {
      subloop_p = TRUE;
      licm_add_loop_preheaders (gen_ctx, node); /* process sub-loops */
    }
  /* See loop_licm where we process only the nested loops: */
  if (subloop_p || loop == curr_cfg->root_loop_node) return;
  loop->u.preheader = NULL;
  if ((e = find_loop_entry_edge (loop->entry->bb)) == NULL) return;
  if ((bb_insn = DLIST_TAIL (bb_insn_t, e->src->bb_insns)) == NULL || bb_insn->insn->code == MIR_JMP
      || !MIR_any_branch_code_p (bb_insn->insn->code)) {
    loop->u.preheader = e->src->loop_node;      /* The preheader already exists */
    e->src->loop_node->u.preheader_loop = loop; /* The preheader already exists */
  } else {
    create_preheader_from_edge (gen_ctx, e, loop);
  }
}

typedef struct {
  bb_insn_t base;
  int64_t off, sz;
} loop_alloca_range_t;

typedef struct {
  int unknown_write_p;
  int n_writes;
  loop_alloca_range_t writes[64];
} loop_write_info_t;

static int loop_alloca_load_invariant_p (gen_ctx_t gen_ctx, loop_node_t loop,
                                         const loop_write_info_t *winfo, MIR_insn_t insn) {
  bb_insn_t base;
  int64_t off, sz, asize;

  if (winfo == NULL || winfo->unknown_write_p) return FALSE;
  if (!move_code_p (insn->code) || insn->ops[0].mode != MIR_OP_VAR
      || insn->ops[1].mode != MIR_OP_VAR_MEM)
    return FALSE;
  if (!ssa_mem_alloca_range (gen_ctx, &insn->ops[1], &base, &off, &sz)) return FALSE;
  if (off < 0) return FALSE;
  if (mov_int_op (base->insn->ops[1].data, &asize) && off + sz > asize) return FALSE;
  /* Ensure base alloca is outside the loop. */
  {
    loop_node_t cur;
    for (cur = loop->parent; cur != NULL; cur = cur->parent)
      if (cur == base->bb->loop_node->parent) break;
    if (cur == NULL) return FALSE;
  }
  for (int i = 0; i < winfo->n_writes; i++) {
    if (winfo->writes[i].base == base
        && !(off + sz <= winfo->writes[i].off || winfo->writes[i].off + winfo->writes[i].sz <= off))
      return FALSE;
  }
  return TRUE;
}

static int loop_invariant_p (gen_ctx_t gen_ctx, loop_node_t loop, bb_insn_t bb_insn,
                             bitmap_t loop_invariant_insn_bitmap,
                             const loop_write_info_t *winfo) {
  MIR_insn_t insn = bb_insn->insn;
  bb_t bb = bb_insn->bb;
  loop_node_t curr_loop;
  int op_num;
  MIR_reg_t var;
  ssa_edge_t se;
  insn_var_iterator_t iter;

  if (MIR_any_branch_code_p (insn->code) || insn->code == MIR_PHI || insn->code == MIR_RET
      || insn->code == MIR_JRET || insn->code == MIR_LABEL || MIR_call_code_p (insn->code)
      || MIR_atomic_code_p (insn->code) || insn->code == MIR_ALLOCA || MIR_BSTART == insn->code
      || insn->code == MIR_BEND || insn->code == MIR_VA_START || insn->code == MIR_VA_ARG
      || insn->code == MIR_VA_BLOCK_ARG || insn->code == MIR_VA_END
      /* possible exception insns: */
      || insn->code == MIR_DIV || insn->code == MIR_DIVS || insn->code == MIR_UDIV
      || insn->code == MIR_UDIVS || insn->code == MIR_MOD || insn->code == MIR_MODS
      || insn->code == MIR_UMOD || insn->code == MIR_UMODS)
    return FALSE;
  for (size_t i = 0; i < insn->nops; i++) {
    if (insn->ops[i].mode == MIR_OP_VAR_MEM) {
      /* Immutable .lc* FP constant-pool loads and non-written exact alloca
         loads in pure inner loops are loop-invariant and hoistable. */
      if (!(i == 1 && move_code_p (insn->code) && insn->ops[0].mode == MIR_OP_VAR
            && (const_pool_mem_p (gen_ctx, &insn->ops[1])
                || loop_alloca_load_invariant_p (gen_ctx, loop, winfo, insn))))
        return FALSE;
    }
    if (insn->ops[i].mode == MIR_OP_VAR && bitmap_bit_p (tied_regs, insn->ops[i].u.var))
      return FALSE;
  }
  FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
    se = insn->ops[op_num].data;
    gen_assert (se != NULL);
    bb_insn = se->def;
    if (loop_invariant_insn_bitmap != NULL
        && bitmap_bit_p (loop_invariant_insn_bitmap, bb_insn->index))
      continue;
    bb = bb_insn->bb;
    for (curr_loop = loop->parent; curr_loop != NULL; curr_loop = curr_loop->parent)
      if (curr_loop == bb->loop_node->parent) break;
    if (curr_loop == NULL) return FALSE;
  }
  return TRUE;
}

static void licm_move_insn (gen_ctx_t gen_ctx, bb_insn_t bb_insn, bb_t to, bb_insn_t before) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_t bb = bb_insn->bb;
  MIR_insn_t insn = bb_insn->insn;
  bb_insn_t last = DLIST_TAIL (bb_insn_t, to->bb_insns);

  gen_assert (before != NULL);
  DLIST_REMOVE (bb_insn_t, bb->bb_insns, bb_insn);
  DLIST_REMOVE (MIR_insn_t, curr_func_item->u.func->insns, insn);
  if (last != NULL && last->insn->code == MIR_JMP) {
    DLIST_INSERT_BEFORE (bb_insn_t, to->bb_insns, last, bb_insn);
    MIR_insert_insn_before (ctx, curr_func_item, last->insn, insn);
  } else {
    DLIST_APPEND (bb_insn_t, to->bb_insns, bb_insn);
    MIR_insert_insn_before (ctx, curr_func_item, before->insn, insn);
  }
  bb_insn->bb = to;
}

static void mark_as_moved (gen_ctx_t gen_ctx, bb_insn_t bb_insn,
                           bitmap_t loop_invariant_bb_insn_bitmap,
                           bitmap_t bb_insns_to_move_bitmap) {
  int op_num;
  MIR_reg_t var;
  insn_var_iterator_t iter;
  ssa_edge_t se;

  VARR_TRUNC (bb_insn_t, temp_bb_insns2, 0);
  VARR_PUSH (bb_insn_t, temp_bb_insns2, bb_insn);
  gen_assert (bitmap_bit_p (loop_invariant_bb_insn_bitmap, bb_insn->index));
  while (VARR_LENGTH (bb_insn_t, temp_bb_insns2) != 0) {
    bb_insn = VARR_POP (bb_insn_t, temp_bb_insns2);
    bitmap_set_bit_p (bb_insns_to_move_bitmap, bb_insn->index);
    /* Follow inputs whose def is itself invariant and not yet marked.  The
       test used to be on BB_INSN (always invariant here), which marked a
       non-invariant def for moving and, on a cycle of defs, never ended. */
    FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num)
    if ((se = bb_insn->insn->ops[op_num].data) != NULL
        && bitmap_bit_p (loop_invariant_bb_insn_bitmap, se->def->index)
        && !bitmap_bit_p (bb_insns_to_move_bitmap, se->def->index))
      VARR_PUSH (bb_insn_t, temp_bb_insns2, se->def);
  }
}

static int non_invariant_use_p (gen_ctx_t gen_ctx, bb_insn_t bb_insn,
                                bitmap_t loop_invariant_bb_insn_bitmap) {
  int op_num;
  MIR_reg_t var;
  insn_var_iterator_t iter;
  ssa_edge_t se;

  FOREACH_OUT_INSN_VAR (gen_ctx, iter, bb_insn->insn, var, op_num) {
    for (se = bb_insn->insn->ops[op_num].data; se != NULL; se = se->next_use)
      if (!bitmap_bit_p (loop_invariant_bb_insn_bitmap, se->use->index)) return TRUE;
  }
  return FALSE;
}

static int expensive_insn_p (MIR_insn_t insn) {
  return insn->code == MIR_MUL || insn->code == MIR_MULS;
}

static bb_insn_t licm_append_new_insn (gen_ctx_t gen_ctx, bb_t to, bb_insn_t next_bb_head,
                                       MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_insn_t bb_insn = create_bb_insn (gen_ctx, insn, to);
  bb_insn_t last = DLIST_TAIL (bb_insn_t, to->bb_insns);

  if (last != NULL && last->insn->code == MIR_JMP) {
    DLIST_INSERT_BEFORE (bb_insn_t, to->bb_insns, last, bb_insn);
    MIR_insert_insn_before (ctx, curr_func_item, last->insn, insn);
  } else {
    gen_assert (next_bb_head != NULL);
    DLIST_APPEND (bb_insn_t, to->bb_insns, bb_insn);
    MIR_insert_insn_before (ctx, curr_func_item, next_bb_head->insn, insn);
  }
  return bb_insn;
}

static MIR_reg_t licm_emit_alloca_addr (gen_ctx_t gen_ctx, bb_t to, bb_insn_t next_bb_head,
                                        bb_insn_t base_alloca, int64_t off,
                                        bb_insn_t *addr_def_out) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_reg_t base_reg = base_alloca->insn->ops[0].u.var;

  if (off == 0) {
    *addr_def_out = base_alloca;
    return base_reg;
  }
  MIR_reg_t off_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
  MIR_insn_t mov_off = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, off_reg),
                                     MIR_new_int_op (ctx, off));
  bb_insn_t mov_bb = licm_append_new_insn (gen_ctx, to, next_bb_head, mov_off);
  MIR_reg_t addr_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
  MIR_insn_t add_in = MIR_new_insn (ctx, MIR_ADD, _MIR_new_var_op (ctx, addr_reg),
                                    _MIR_new_var_op (ctx, base_reg),
                                    _MIR_new_var_op (ctx, off_reg));
  bb_insn_t add_bb = licm_append_new_insn (gen_ctx, to, next_bb_head, add_in);
  add_ssa_edge (gen_ctx, base_alloca, 0, add_bb, 1);
  add_ssa_edge (gen_ctx, mov_bb, 0, add_bb, 2);
  *addr_def_out = add_bb;
  return addr_reg;
}

/* Promote read-modify-write and store-then-load exact-offset MIR_ALLOCA scalar
   slots inside pure single-BB innermost loops (e.g. Vec3f p = p + v * dt) into
   loop-carried SSA registers, loading in preheader and writing back on exit. */
static int loop_promote_alloca (gen_ctx_t gen_ctx, loop_node_t loop) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  bb_t bb_header, pre_bb, exit_dst, exit_bb = NULL;
  edge_t in0, in1, out0, out1, exit_edge;
  int pre_phi_op, back_phi_op;
  bb_insn_t header_head, exit_next_head = NULL;

  if (loop->entry == NULL || loop->u.preheader == NULL) return FALSE;
  bb_header = loop->entry->bb;
  pre_bb = loop->u.preheader->bb;
  if (bb_header == NULL || pre_bb == NULL) return FALSE;
  /* Require single-BB innermost loop. */
  if (DLIST_HEAD (loop_node_t, loop->children) != DLIST_TAIL (loop_node_t, loop->children)
      || DLIST_HEAD (loop_node_t, loop->children)->bb != bb_header)
    return FALSE;
  header_head = DLIST_HEAD (bb_insn_t, bb_header->bb_insns);
  if (header_head == NULL || header_head->insn->code != MIR_LABEL) return FALSE;
  /* Exactly 2 in-edges: pre_bb and self back-edge. */
  in0 = DLIST_HEAD (in_edge_t, bb_header->in_edges);
  in1 = DLIST_TAIL (in_edge_t, bb_header->in_edges);
  if (in0 == NULL || in1 == NULL || in0 == in1 || DLIST_NEXT (in_edge_t, in0) != in1) return FALSE;
  if (in0->src == pre_bb && in1->src == bb_header) {
    pre_phi_op = 1;
    back_phi_op = 2;
  } else if (in1->src == pre_bb && in0->src == bb_header) {
    pre_phi_op = 2;
    back_phi_op = 1;
  } else {
    return FALSE;
  }
  /* Exactly 2 out-edges: self back-edge and a fall-through exit edge. */
  out0 = DLIST_HEAD (out_edge_t, bb_header->out_edges);
  out1 = DLIST_TAIL (out_edge_t, bb_header->out_edges);
  if (out0 == NULL || out1 == NULL || out0 == out1 || DLIST_NEXT (out_edge_t, out0) != out1)
    return FALSE;
  if (out0->dst == bb_header && out1->dst != bb_header)
    exit_edge = out1;
  else if (out1->dst == bb_header && out0->dst != bb_header)
    exit_edge = out0;
  else
    return FALSE;
  exit_dst = exit_edge->dst;
  if (!exit_edge->fall_through_p || exit_dst->index == 1 || DLIST_NEXT (bb_t, bb_header) != exit_dst
      || DLIST_HEAD (bb_insn_t, exit_dst->bb_insns) == NULL)
    return FALSE;

  /* Scan bb_header: reject any call/atomic/alloca or non-exact memory access. */
  typedef struct {
    bb_insn_t base;
    int64_t off, sz;
    MIR_type_t type;
    MIR_alias_t alias, nonalias;
    int has_load, has_store, load_before_store, tainted;
  } promo_slot_t;
  promo_slot_t slots[32];
  int n_slots = 0;

  for (bb_insn_t bi = DLIST_HEAD (bb_insn_t, bb_header->bb_insns); bi != NULL;
       bi = DLIST_NEXT (bb_insn_t, bi)) {
    MIR_insn_t insn = bi->insn;
    if (MIR_call_code_p (insn->code) || MIR_atomic_code_p (insn->code) || insn->code == MIR_ALLOCA
        || insn->code == MIR_BSTART || insn->code == MIR_BEND || insn->code == MIR_VA_START
        || insn->code == MIR_VA_ARG || insn->code == MIR_VA_BLOCK_ARG)
      return FALSE;
    int has_mem = FALSE;
    for (size_t k = 0; k < insn->nops; k++)
      if (insn->ops[k].mode == MIR_OP_VAR_MEM) has_mem = TRUE;
    if (!has_mem) continue;
    if (!move_code_p (insn->code)) return FALSE;
    int is_store = insn->ops[0].mode == MIR_OP_VAR_MEM;
    MIR_op_t *mop = is_store ? &insn->ops[0] : &insn->ops[1];
    MIR_op_t *vop = is_store ? &insn->ops[1] : &insn->ops[0];
    if (!is_store && const_pool_mem_p (gen_ctx, mop)) continue;
    bb_insn_t base;
    int64_t off, sz, asize;
    if (!ssa_mem_alloca_range (gen_ctx, mop, &base, &off, &sz)) return FALSE;
    if (base->bb == bb_header || off < 0) return FALSE;
    if (mov_int_op (base->insn->ops[1].data, &asize) && off + sz > asize) return FALSE;
    int ok_type = (mop->u.var_mem.type == MIR_T_F || mop->u.var_mem.type == MIR_T_D
                   || mop->u.var_mem.type == MIR_T_I64 || mop->u.var_mem.type == MIR_T_U64
                   || mop->u.var_mem.type == MIR_T_P || mop->u.var_mem.type == MIR_T_I32
                   || mop->u.var_mem.type == MIR_T_U32);
    int ok_val = (vop->mode == MIR_OP_VAR && (!is_store || vop->data != NULL)
                  && !bitmap_bit_p (tied_regs, vop->u.var));
    int found = -1;
    for (int s = 0; s < n_slots; s++) {
      if (slots[s].base != base) continue;
      if (slots[s].off == off && slots[s].sz == sz) {
        found = s;
        if (slots[s].type != mop->u.var_mem.type) slots[s].tainted = TRUE;
      } else if (!(off + sz <= slots[s].off || slots[s].off + slots[s].sz <= off)) {
        slots[s].tainted = TRUE;
        ok_type = FALSE;
      }
    }
    if (found < 0) {
      if (n_slots >= 32) return FALSE;
      found = n_slots++;
      slots[found].base = base;
      slots[found].off = off;
      slots[found].sz = sz;
      slots[found].type = mop->u.var_mem.type;
      slots[found].alias = mop->u.var_mem.alias;
      slots[found].nonalias = mop->u.var_mem.nonalias;
      slots[found].has_load = FALSE;
      slots[found].has_store = FALSE;
      slots[found].load_before_store = FALSE;
      slots[found].tainted = FALSE;
    }
    if (!ok_type || !ok_val) slots[found].tainted = TRUE;
    if (is_store) {
      slots[found].has_store = TRUE;
    } else {
      if (!slots[found].has_store) slots[found].load_before_store = TRUE;
      slots[found].has_load = TRUE;
    }
  }

  /* Pick up to 6 clean slots that have at least one store and one load. */
  int cand[6], n_cand = 0;
  for (int s = 0; s < n_slots && n_cand < 6; s++) {
    if (!slots[s].tainted && slots[s].has_store && slots[s].has_load) cand[n_cand++] = s;
  }
  if (n_cand == 0) return FALSE;

  /* Prepare a dedicated fall-through exit_bb for writeback stores. */
  if (DLIST_HEAD (in_edge_t, exit_dst->in_edges) == DLIST_TAIL (in_edge_t, exit_dst->in_edges)
      && DLIST_HEAD (bb_insn_t, exit_dst->bb_insns)->insn->code != MIR_PHI) {
    /* Split anyway with a clean new_bb before exit_dst so we never disturb
       exit_dst's leading label or phis. */
  }
  {
    bb_t new_bb = create_bb (gen_ctx, NULL);
    loop_node_t bb_ln = create_loop_node (gen_ctx, new_bb);
    loop_node_t parent = loop->parent;
    add_new_bb (gen_ctx, new_bb);
    DLIST_REMOVE (bb_t, curr_cfg->bbs, new_bb);
    DLIST_INSERT_AFTER (bb_t, curr_cfg->bbs, bb_header, new_bb);
    bb_ln->parent = parent;
    DLIST_APPEND (loop_node_t, parent->children, bb_ln);
    edge_t e_out = create_edge (gen_ctx, new_bb, exit_dst, TRUE, TRUE);
    DLIST_REMOVE (in_edge_t, exit_dst->in_edges, e_out);
    DLIST_INSERT_BEFORE (in_edge_t, exit_dst->in_edges, exit_edge, e_out);
    DLIST_REMOVE (in_edge_t, exit_dst->in_edges, exit_edge);
    exit_edge->dst = new_bb;
    DLIST_APPEND (in_edge_t, new_bb->in_edges, exit_edge);
    exit_bb = new_bb;
    exit_next_head = DLIST_HEAD (bb_insn_t, exit_dst->bb_insns);
  }

  /* Promote each candidate slot. */
  for (int ci = 0; ci < n_cand; ci++) {
    promo_slot_t *sl = &slots[cand[ci]];
    MIR_type_t rtype = (sl->type == MIR_T_F || sl->type == MIR_T_D) ? sl->type : MIR_T_I64;
    MIR_insn_code_t mv_code
      = (sl->type == MIR_T_F) ? MIR_FMOV : (sl->type == MIR_T_D) ? MIR_DMOV : MIR_MOV;
    bb_insn_t curr_def_bb = NULL;
    int curr_def_op = 0;
    MIR_reg_t curr_def_reg = MIR_NON_VAR;
    bb_insn_t phi_bb = NULL;

    if (sl->load_before_store) {
      /* Load initial value in pre_bb and create phi at top of bb_header. */
      bb_insn_t pre_addr_def = NULL;
      MIR_reg_t pre_addr_reg
        = licm_emit_alloca_addr (gen_ctx, pre_bb, header_head, sl->base, sl->off, &pre_addr_def);
      MIR_reg_t init_reg = gen_new_temp_reg (gen_ctx, rtype, func);
      MIR_op_t pre_mop = _MIR_new_var_mem_op (ctx, sl->type, 0, pre_addr_reg, MIR_NON_VAR, 1);
      pre_mop.u.var_mem.alias = sl->alias;
      pre_mop.u.var_mem.nonalias = sl->nonalias;
      MIR_insn_t init_ld = MIR_new_insn (ctx, mv_code, _MIR_new_var_op (ctx, init_reg), pre_mop);
      bb_insn_t init_bb = licm_append_new_insn (gen_ctx, pre_bb, header_head, init_ld);
      add_ssa_edge (gen_ctx, pre_addr_def, 0, init_bb, 1);

      MIR_reg_t phi_reg = gen_new_temp_reg (gen_ctx, rtype, func);
      MIR_op_t pops[3];
      pops[0] = _MIR_new_var_op (ctx, phi_reg);
      pops[pre_phi_op] = _MIR_new_var_op (ctx, init_reg);
      pops[back_phi_op] = _MIR_new_var_op (ctx, phi_reg); /* patched below */
      MIR_insn_t phi_in = MIR_new_insn_arr (ctx, MIR_PHI, 3, pops);
      MIR_insert_insn_after (ctx, curr_func_item, header_head->insn, phi_in);
      phi_bb = create_bb_insn (gen_ctx, phi_in, bb_header);
      DLIST_INSERT_AFTER (bb_insn_t, bb_header->bb_insns, header_head, phi_bb);
      add_ssa_edge (gen_ctx, init_bb, 0, phi_bb, pre_phi_op);
      curr_def_bb = phi_bb;
      curr_def_op = 0;
      curr_def_reg = phi_reg;
    }

    /* Rewrite loads & stores of this slot inside bb_header. */
    for (bb_insn_t bi = DLIST_HEAD (bb_insn_t, bb_header->bb_insns), next_bi; bi != NULL;
         bi = next_bi) {
      next_bi = DLIST_NEXT (bb_insn_t, bi);
      MIR_insn_t insn = bi->insn;
      if (!move_code_p (insn->code)) continue;
      int is_store = insn->ops[0].mode == MIR_OP_VAR_MEM;
      int is_load = insn->ops[1].mode == MIR_OP_VAR_MEM;
      if (!is_store && !is_load) continue;
      MIR_op_t *mop = is_store ? &insn->ops[0] : &insn->ops[1];
      bb_insn_t b;
      int64_t o, sz;
      if (!ssa_mem_alloca_range (gen_ctx, mop, &b, &o, &sz)) continue;
      if (b != sl->base || o != sl->off || sz != sl->sz) continue;

      if (is_load) {
        gen_assert (curr_def_bb != NULL);
        if (insn->ops[1].data != NULL) remove_ssa_edge (gen_ctx, insn->ops[1].data);
        insn->code = mv_code;
        insn->ops[1] = _MIR_new_var_op (ctx, curr_def_reg);
        insn->ops[1].data = NULL;
        add_ssa_edge (gen_ctx, curr_def_bb, curr_def_op, bi, 1);
      } else {
        ssa_edge_t vse = (ssa_edge_t) insn->ops[1].data;
        gen_assert (vse != NULL);
        curr_def_bb = vse->def;
        curr_def_op = vse->def_op_num;
        curr_def_reg = insn->ops[1].u.var;
        if (sl->type == MIR_T_I32 || sl->type == MIR_T_U32) {
          MIR_reg_t ext_reg = gen_new_temp_reg (gen_ctx, MIR_T_I64, func);
          MIR_insn_t ext_in
            = MIR_new_insn (ctx, sl->type == MIR_T_I32 ? MIR_EXT32 : MIR_UEXT32,
                            _MIR_new_var_op (ctx, ext_reg), _MIR_new_var_op (ctx, curr_def_reg));
          MIR_insert_insn_before (ctx, curr_func_item, insn, ext_in);
          bb_insn_t ext_bb = create_bb_insn (gen_ctx, ext_in, bb_header);
          DLIST_INSERT_BEFORE (bb_insn_t, bb_header->bb_insns, bi, ext_bb);
          add_ssa_edge (gen_ctx, curr_def_bb, curr_def_op, ext_bb, 1);
          curr_def_bb = ext_bb;
          curr_def_op = 0;
          curr_def_reg = ext_reg;
        }
        ssa_delete_insn (gen_ctx, insn);
      }
    }

    gen_assert (curr_def_bb != NULL);
    if (phi_bb != NULL) {
      phi_bb->insn->ops[back_phi_op] = _MIR_new_var_op (ctx, curr_def_reg);
      phi_bb->insn->ops[back_phi_op].data = NULL;
      add_ssa_edge (gen_ctx, curr_def_bb, curr_def_op, phi_bb, back_phi_op);
    }

    /* Emit final writeback store in exit_bb. */
    bb_insn_t ex_addr_def = NULL;
    MIR_reg_t ex_addr_reg
      = licm_emit_alloca_addr (gen_ctx, exit_bb, exit_next_head, sl->base, sl->off, &ex_addr_def);
    MIR_op_t ex_mop = _MIR_new_var_mem_op (ctx, sl->type, 0, ex_addr_reg, MIR_NON_VAR, 1);
    ex_mop.u.var_mem.alias = sl->alias;
    ex_mop.u.var_mem.nonalias = sl->nonalias;
    MIR_insn_t ex_st = MIR_new_insn (ctx, mv_code, ex_mop, _MIR_new_var_op (ctx, curr_def_reg));
    bb_insn_t ex_st_bb = licm_append_new_insn (gen_ctx, exit_bb, exit_next_head, ex_st);
    add_ssa_edge (gen_ctx, ex_addr_def, 0, ex_st_bb, 0);
    add_ssa_edge (gen_ctx, curr_def_bb, curr_def_op, ex_st_bb, 1);
  }
  return TRUE;
}

static int loop_licm (gen_ctx_t gen_ctx, loop_node_t loop) {
  MIR_insn_t insn;
  bb_insn_t bb_insn;
  loop_node_t node;
  int subloop_p = FALSE, move_p = FALSE, op_num;
  MIR_reg_t var;
  ssa_edge_t se;
  insn_var_iterator_t iter;
  bitmap_t loop_invariant_bb_insn_bitmap = temp_bitmap;
  bitmap_t bb_insns_to_move_bitmap = temp_bitmap2;
  VARR (bb_insn_t) *loop_invariant_bb_insns = temp_bb_insns;
  loop_write_info_t winfo;

  for (node = DLIST_HEAD (loop_node_t, loop->children); node != NULL;
       node = DLIST_NEXT (loop_node_t, node))
    if (node->bb == NULL) {
      subloop_p = TRUE;
      if (loop_licm (gen_ctx, node)) move_p = TRUE; /* process sub-loops first */
    }
  if (subloop_p || curr_cfg->root_loop_node == loop || loop->u.preheader == NULL)
    return move_p; /* e.g. root or unreachable root */
  if (loop_promote_alloca (gen_ctx, loop)) move_p = TRUE;
  /* Collect exact-alloca stores in this loop so non-overlapping alloca loads
     can be hoisted by LICM below. */
  winfo.unknown_write_p = FALSE;
  winfo.n_writes = 0;
  for (node = DLIST_HEAD (loop_node_t, loop->children); node != NULL && !winfo.unknown_write_p;
       node = DLIST_NEXT (loop_node_t, node)) {
    if (node->bb == NULL) continue;
    for (bb_insn = DLIST_HEAD (bb_insn_t, node->bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      insn = bb_insn->insn;
      if (MIR_call_code_p (insn->code) || MIR_atomic_code_p (insn->code)
          || insn->code == MIR_ALLOCA || insn->code == MIR_VA_START || insn->code == MIR_VA_ARG
          || insn->code == MIR_VA_BLOCK_ARG) {
        winfo.unknown_write_p = TRUE;
        break;
      }
      if (insn->nops > 0 && insn->ops[0].mode == MIR_OP_VAR_MEM) {
        bb_insn_t wb;
        int64_t wo, ws;
        if (!move_code_p (insn->code) || winfo.n_writes >= 64
            || !ssa_mem_alloca_range (gen_ctx, &insn->ops[0], &wb, &wo, &ws)) {
          winfo.unknown_write_p = TRUE;
          break;
        }
        winfo.writes[winfo.n_writes].base = wb;
        winfo.writes[winfo.n_writes].off = wo;
        winfo.writes[winfo.n_writes].sz = ws;
        winfo.n_writes++;
      }
    }
  }
  DEBUG (2, {
    fprintf (debug_file, "Processing Loop%3lu for loop invariant motion:\n",
             (unsigned long) loop->index);
  });
  VARR_TRUNC (bb_insn_t, loop_invariant_bb_insns, 0);
  bitmap_clear (loop_invariant_bb_insn_bitmap);
  for (node = DLIST_HEAD (loop_node_t, loop->children); node != NULL;
       node = DLIST_NEXT (loop_node_t, node)) {
    if (node->bb == NULL) continue; /* skip subloops */
    for (bb_insn = DLIST_HEAD (bb_insn_t, node->bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
      if (loop_invariant_p (gen_ctx, loop, bb_insn, NULL, &winfo)) { /* Push start invariants */
        VARR_PUSH (bb_insn_t, loop_invariant_bb_insns, bb_insn);
        bitmap_set_bit_p (loop_invariant_bb_insn_bitmap, bb_insn->index);
      }
  }
  for (size_t i = 0; i < VARR_LENGTH (bb_insn_t, loop_invariant_bb_insns); i++) {
    /* Add insns becoming invariant if we move its inputs: */
    bb_insn = VARR_GET (bb_insn_t, loop_invariant_bb_insns, i);
    insn = bb_insn->insn;
    FOREACH_OUT_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
      for (se = insn->ops[op_num].data; se != NULL; se = se->next_use) {
        /* Only uses in this loop's own BBs, as for the start invariants: a
           use after the loop (or in a sibling) must not move into the
           preheader -- it can run conditionally, or after a def that
           stays put (`xors r, i_69, i_68` above its own load of i_69). */
        if (se->use->bb->loop_node == NULL || se->use->bb->loop_node->parent != loop) continue;
        if (loop_invariant_p (gen_ctx, loop, se->use, loop_invariant_bb_insn_bitmap, &winfo)
            && bitmap_set_bit_p (loop_invariant_bb_insn_bitmap, se->use->index))
          VARR_PUSH (bb_insn_t, loop_invariant_bb_insns, se->use);
      }
    }
  }
  bitmap_clear (bb_insns_to_move_bitmap);
  for (int i = (int) VARR_LENGTH (bb_insn_t, loop_invariant_bb_insns) - 1; i >= 0; i--) {
    bb_insn = VARR_GET (bb_insn_t, loop_invariant_bb_insns, i);
    insn = bb_insn->insn;
    DEBUG (2, {
      fprintf (debug_file, "  Considering invariant ");
      print_bb_insn (gen_ctx, bb_insn, FALSE);
    });
    if (bitmap_bit_p (bb_insns_to_move_bitmap, bb_insn->index)) {
      DEBUG (2, { fprintf (debug_file, "     -- already marked as moved\n"); });
      continue;
    }
    if (expensive_insn_p (insn)) {
      DEBUG (2, { fprintf (debug_file, "     -- marked as moved becuase it is costly\n"); });
      mark_as_moved (gen_ctx, bb_insn, loop_invariant_bb_insn_bitmap, bb_insns_to_move_bitmap);
      continue;
    }
    int can_be_moved = TRUE, input_var_p = FALSE;
    FOREACH_IN_INSN_VAR (gen_ctx, iter, insn, var, op_num) {
      input_var_p = TRUE;
      if ((se = insn->ops[op_num].data) != NULL
          && bitmap_bit_p (loop_invariant_bb_insn_bitmap, se->def->index)
          && !bitmap_bit_p (bb_insns_to_move_bitmap, se->def->index)
          && non_invariant_use_p (gen_ctx, se->def, loop_invariant_bb_insn_bitmap)) {
        can_be_moved = FALSE;
        break;
      }
    }
    DEBUG (2, {
      if (input_var_p)
        fprintf (debug_file, "     -- %s be moved because reg presure consideration\n",
                 can_be_moved ? "can" : "can't");
      else
        fprintf (debug_file, "     -- can't be moved because single insn\n");
    });
    if (can_be_moved && input_var_p)
      mark_as_moved (gen_ctx, bb_insn, loop_invariant_bb_insn_bitmap, bb_insns_to_move_bitmap);
  }
  for (size_t i = 0; i < VARR_LENGTH (bb_insn_t, loop_invariant_bb_insns); i++) {
    bb_insn = VARR_GET (bb_insn_t, loop_invariant_bb_insns, i);
    if (!bitmap_bit_p (bb_insns_to_move_bitmap, bb_insn->index)) continue;
    insn = bb_insn->insn;
    DEBUG (2, {
      fprintf (debug_file, "  Move invariant (target bb%lu) %-5lu",
               (unsigned long) loop->u.preheader->bb->index, (unsigned long) bb_insn->index);
      print_bb_insn (gen_ctx, bb_insn, FALSE);
    });
    licm_move_insn (gen_ctx, bb_insn, loop->u.preheader->bb,
                    DLIST_HEAD (bb_insn_t, loop->entry->bb->bb_insns));
    move_p = TRUE;
  }
  return move_p;
}

static int licm (gen_ctx_t gen_ctx) {
  loop_node_t node;
  for (node = DLIST_HEAD (loop_node_t, curr_cfg->root_loop_node->children); node != NULL;
       node = DLIST_NEXT (loop_node_t, node))
    if (node->bb == NULL) break;
  if (node == NULL) return FALSE; /* no loops */
  licm_add_loop_preheaders (gen_ctx, curr_cfg->root_loop_node);
  return loop_licm (gen_ctx, curr_cfg->root_loop_node);
}

/* New Page */

/* Pressure relief */

static int pressure_relief (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t insn;
  bb_insn_t bb_insn, next_bb_insn, use;
  loop_node_t loop;
  ssa_edge_t se;
  int moved_p = FALSE;

  DEBUG (2, { fprintf (debug_file, "+++++++++++++Pressure Relief:\n"); });
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = next_bb_insn) {
      next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
      insn = bb_insn->insn;
      if (!move_code_p (insn->code) || insn->ops[0].mode != MIR_OP_VAR
          || insn->ops[1].mode == MIR_OP_VAR || insn->ops[1].mode == MIR_OP_VAR_MEM
          || (se = insn->ops[0].data) == NULL || se->next_use != NULL || (use = se->use)->bb == bb
          || use->insn->code == MIR_PHI)
        continue;
      if ((loop = use->bb->loop_node) != NULL) {
        for (loop = loop->parent; loop != NULL; loop = loop->parent)
          if (loop == bb->loop_node->parent) break;
        if (loop != NULL) continue; /* avoid move into a loop */
      }
      /* One use in another BB: move closer */
      DEBUG (2, {
        fprintf (debug_file, "  Move insn %-5lu", (unsigned long) bb_insn->index);
        MIR_output_insn (ctx, debug_file, insn, func, FALSE);
        fprintf (debug_file, "  before insn %-5lu", (unsigned long) use->index);
        MIR_output_insn (ctx, debug_file, use->insn, func, TRUE);
      });
      gen_move_insn_before (gen_ctx, use->insn, insn);
      moved_p = TRUE;
    }
  return moved_p;
}

/* New Page */

/* SSA insn combining is done on conventional SSA (to work with move insns) in reverse insn order.
   We combine addresses and cmp and branch case.  Copy prop before permits to ignore moves for
   combining. It is the last SSA pass as it makes ssa edges unreachable from uses (in
   mem[base,index] case). Advantages in comparison with combining after RA:
     o no artificial dependencies on a hard reg assigned to different regs
     o no missed dependencies on spilled regs */

typedef struct addr_info {
  MIR_type_t type;
  MIR_disp_t disp;
  MIR_op_t *base, *index; /* var operands can be used for memory base and index */
  MIR_scale_t scale;
} addr_info_t;

static int get_int_const (gen_ctx_t gen_ctx, MIR_op_t *op_ref, int64_t *c) {
  if (op_ref->mode == MIR_OP_VAR) {
    ssa_edge_t se = op_ref->data;
    if (se == NULL || se->def->insn->code != MIR_MOV) return FALSE;
    op_ref = &se->def->insn->ops[1];
  }
  if (op_ref->mode == MIR_OP_INT || op_ref->mode == MIR_OP_UINT) {
    *c = op_ref->u.i;
  } else if (op_ref->mode == MIR_OP_REF && op_ref->u.ref->item_type != MIR_func_item) {
    *c = get_ref_value (gen_ctx, op_ref);
  } else {
    return FALSE;
  }
  return TRUE;
}

static int cycle_phi_p (bb_insn_t bb_insn) { /* we are not in pure SSA at this stage */
  /* After make_conventional_ssa every phi destination register is multiply-defined:
     copies at the tails of ALL predecessor blocks redefine it.  Tracing an address
     chain through any phi into a use in another block can therefore cross such a
     redefinition (e.g. a loop-latch copy on the path header->latch->use block),
     folding the wrong iteration's value into a mem operand.  The previous check
     (a phi operand defined in the phi's own block) only caught single-block
     (self-loop) loops and miscompiled multi-block loop bodies, e.g.
     `while (j + 1 < n && !(s[j] == '\r' && s[j + 1] == '\n')) j++;`
     (see classyc bugs/001).  Treat every phi as a barrier: only same-block uses
     are provably safe, and callers already permit those via the from_bb test. */
  return bb_insn->insn->code == MIR_PHI;
}

static int var_plus_const (gen_ctx_t gen_ctx, ssa_edge_t se, bb_t from_bb, MIR_op_t **var_op_ref,
                           int64_t *c) {
  if (se == NULL) return FALSE; /* e.g. for arg */
  gen_assert (*var_op_ref != NULL && (*var_op_ref)->mode == MIR_OP_VAR);
  MIR_reg_t reg = (*var_op_ref)->u.var - MAX_HARD_REG;
  if (MIR_reg_hard_reg_name (gen_ctx->ctx, reg, curr_func_item->u.func) != NULL) return FALSE;
  MIR_insn_t insn = se->def->insn;
  MIR_op_t *res_ref = NULL;
  *c = 0;
  if (insn->code == MIR_MOV && insn->ops[1].mode == MIR_OP_VAR) {
    res_ref = &insn->ops[1];
  } else if ((insn->code == MIR_ADD || insn->code == MIR_SUB) && insn->ops[1].mode == MIR_OP_VAR
             && get_int_const (gen_ctx, &insn->ops[2], c)) {
    res_ref = &insn->ops[1];
    if (insn->code == MIR_SUB) *c = -*c;
  } else if (insn->code == MIR_ADD && insn->ops[2].mode == MIR_OP_VAR
             && get_int_const (gen_ctx, &insn->ops[1], c)) {
    res_ref = &insn->ops[2];
  } else {
    return FALSE;
  }
  if ((se = res_ref->data) != NULL && se->def->bb != from_bb && cycle_phi_p (se->def)) return FALSE;
  *var_op_ref = res_ref;
  return TRUE;
}

static int var_mult_const (gen_ctx_t gen_ctx, ssa_edge_t se, bb_t from_bb, MIR_op_t **var_op_ref,
                           int64_t *c) {
  if (se == NULL) return FALSE; /* e.g. for arg */
  gen_assert (*var_op_ref != NULL && (*var_op_ref)->mode == MIR_OP_VAR);
  MIR_reg_t reg = (*var_op_ref)->u.var - MAX_HARD_REG;
  if (MIR_reg_hard_reg_name (gen_ctx->ctx, reg, curr_func_item->u.func) != NULL) return FALSE;
  MIR_insn_t insn = se->def->insn;
  MIR_op_t *res_ref = NULL;
  *c = 0;
  if ((insn->code == MIR_MUL || insn->code == MIR_LSH) && insn->ops[1].mode == MIR_OP_VAR
      && get_int_const (gen_ctx, &insn->ops[2], c)) {
    res_ref = &insn->ops[1];
    if (insn->code == MIR_LSH) {
      if (*c < 0 || *c >= (int) sizeof (int64_t) * 8)
        res_ref = NULL;
      else
        *c = (int64_t) 1 << *c;
    }
  } else if (insn->code == MIR_MUL && insn->ops[2].mode == MIR_OP_VAR
             && get_int_const (gen_ctx, &insn->ops[1], c)) {
    res_ref = &insn->ops[2];
  }
  if (res_ref == NULL) return FALSE;
  if (*c < 0 || *c > MIR_MAX_SCALE) return FALSE;
  if ((se = res_ref->data) != NULL && se->def->bb != from_bb && cycle_phi_p (se->def)) return FALSE;
  *var_op_ref = res_ref;
  return TRUE;
}

static int var_plus_var (gen_ctx_t gen_ctx, ssa_edge_t se, bb_t from_bb, MIR_op_t **var_op_ref1,
                         MIR_op_t **var_op_ref2) {
  if (se == NULL) return FALSE; /* e.g. for arg */
  gen_assert (*var_op_ref1 != NULL && (*var_op_ref1)->mode == MIR_OP_VAR && *var_op_ref2 == NULL);
  MIR_reg_t reg = (*var_op_ref1)->u.var - MAX_HARD_REG;
  if (MIR_reg_hard_reg_name (gen_ctx->ctx, reg, curr_func_item->u.func) != NULL) return FALSE;
  MIR_insn_t insn = se->def->insn;
  if (insn->code != MIR_ADD || insn->ops[1].mode != MIR_OP_VAR || insn->ops[2].mode != MIR_OP_VAR)
    return FALSE;
  if ((se = insn->ops[1].data) != NULL && se->def->bb != from_bb && cycle_phi_p (se->def))
    return FALSE;
  if ((se = insn->ops[2].data) != NULL && se->def->bb != from_bb && cycle_phi_p (se->def))
    return FALSE;
  *var_op_ref1 = &insn->ops[1];
  *var_op_ref2 = &insn->ops[2];
  return TRUE;
}

static int addr_info_eq_p (addr_info_t *addr1, addr_info_t *addr2) {
  return (addr1->type == addr2->type && addr1->disp == addr2->disp && addr1->base == addr2->base
          && addr1->index == addr2->index && addr1->scale == addr2->scale);
}

static int addr_info_ok_p (gen_ctx_t gen_ctx, addr_info_t *addr) {
  MIR_op_t mem_op
    = _MIR_new_var_mem_op (gen_ctx->ctx, addr->type, addr->disp,
                           addr->base == NULL ? MIR_NON_VAR : addr->base->u.var,
                           addr->index == NULL ? MIR_NON_VAR : addr->index->u.var, addr->scale);
  return target_memory_ok_p (gen_ctx, &mem_op);
}

static int update_addr_p (gen_ctx_t gen_ctx, bb_t from_bb, MIR_op_t *mem_op_ref,
                          MIR_op_t *temp_op_ref, addr_info_t *addr_info) {
  int temp_int, stop_base_p = FALSE, stop_index_p = TRUE, temp_stop_index_p;
  int64_t c;
  addr_info_t temp_addr_info;

  gen_assert (mem_op_ref->mode == MIR_OP_VAR_MEM && mem_op_ref->u.var_mem.index == MIR_NON_VAR);
  if (mem_op_ref->u.var_mem.base == MIR_NON_VAR) return FALSE;
  *temp_op_ref = _MIR_new_var_op (gen_ctx->ctx, mem_op_ref->u.var_mem.base);
  temp_op_ref->data = mem_op_ref->data;
  addr_info->type = mem_op_ref->u.var_mem.type;
  addr_info->disp = mem_op_ref->u.var_mem.disp;
  addr_info->scale = 1;
  addr_info->base = temp_op_ref;
  addr_info->index = NULL;
  for (int change_p = FALSE;;) {
    temp_addr_info = *addr_info;
    temp_stop_index_p = stop_index_p;
    if (!stop_base_p) {
      if (var_plus_const (gen_ctx, addr_info->base->data, from_bb, &addr_info->base, &c)) {
        addr_info->disp += c;
      } else if (addr_info->scale == 1
                 && var_mult_const (gen_ctx, addr_info->base->data, from_bb, &addr_info->base,
                                    &c)) {
        if (c != 1) {
          SWAP (addr_info->base, addr_info->index, temp_op_ref);
          SWAP (stop_base_p, stop_index_p, temp_int);
          addr_info->scale = (MIR_scale_t) c;
        }
      } else if (addr_info->index == NULL
                 && var_plus_var (gen_ctx, addr_info->base->data, from_bb, &addr_info->base,
                                  &addr_info->index)) {
        stop_index_p = FALSE;
      }
    }
    if (!addr_info_eq_p (addr_info, &temp_addr_info) && addr_info_ok_p (gen_ctx, addr_info)) {
      change_p = TRUE;
      continue;
    }
    *addr_info = temp_addr_info;
    stop_index_p = temp_stop_index_p;
    stop_base_p = TRUE;
    if (stop_index_p) return change_p;
    if (var_plus_const (gen_ctx, addr_info->index->data, from_bb, &addr_info->index, &c)) {
      addr_info->disp += c * addr_info->scale;
    } else if (var_mult_const (gen_ctx, addr_info->index->data, from_bb, &addr_info->index, &c)) {
      addr_info->scale *= (MIR_scale_t) c;
    } else {
      gen_assert (addr_info->base != NULL || addr_info->scale != 1);
    }
    if (!addr_info_eq_p (addr_info, &temp_addr_info) && addr_info_ok_p (gen_ctx, addr_info)) {
      change_p = TRUE;
      continue;
    }
    *addr_info = temp_addr_info;
    return change_p;
  }
}

static MIR_insn_code_t get_combined_br_code (int true_p, MIR_insn_code_t cmp_code) {
  switch (cmp_code) {
  case MIR_EQ: return true_p ? MIR_BEQ : MIR_BNE;
  case MIR_EQS: return true_p ? MIR_BEQS : MIR_BNES;
  case MIR_NE: return true_p ? MIR_BNE : MIR_BEQ;
  case MIR_NES: return true_p ? MIR_BNES : MIR_BEQS;
  case MIR_LT: return true_p ? MIR_BLT : MIR_BGE;
  case MIR_LTS: return true_p ? MIR_BLTS : MIR_BGES;
  case MIR_ULT: return true_p ? MIR_UBLT : MIR_UBGE;
  case MIR_ULTS: return true_p ? MIR_UBLTS : MIR_UBGES;
  case MIR_LE: return true_p ? MIR_BLE : MIR_BGT;
  case MIR_LES: return true_p ? MIR_BLES : MIR_BGTS;
  case MIR_ULE: return true_p ? MIR_UBLE : MIR_UBGT;
  case MIR_ULES: return true_p ? MIR_UBLES : MIR_UBGTS;
  case MIR_GT: return true_p ? MIR_BGT : MIR_BLE;
  case MIR_GTS: return true_p ? MIR_BGTS : MIR_BLES;
  case MIR_UGT: return true_p ? MIR_UBGT : MIR_UBLE;
  case MIR_UGTS: return true_p ? MIR_UBGTS : MIR_UBLES;
  case MIR_GE: return true_p ? MIR_BGE : MIR_BLT;
  case MIR_GES: return true_p ? MIR_BGES : MIR_BLTS;
  case MIR_UGE: return true_p ? MIR_UBGE : MIR_UBLT;
  case MIR_UGES:
    return true_p ? MIR_UBGES : MIR_UBLTS;
    /* Cannot revert in the false case for IEEE754: */
  case MIR_FEQ: return true_p ? MIR_FBEQ : MIR_INSN_BOUND;
  case MIR_DEQ: return true_p ? MIR_DBEQ : MIR_INSN_BOUND;
  case MIR_LDEQ: return true_p ? MIR_LDBEQ : MIR_INSN_BOUND;
  case MIR_FNE: return true_p ? MIR_FBNE : MIR_INSN_BOUND;
  case MIR_DNE: return true_p ? MIR_DBNE : MIR_INSN_BOUND;
  case MIR_LDNE: return true_p ? MIR_LDBNE : MIR_INSN_BOUND;
  case MIR_FLT: return true_p ? MIR_FBLT : MIR_INSN_BOUND;
  case MIR_DLT: return true_p ? MIR_DBLT : MIR_INSN_BOUND;
  case MIR_LDLT: return true_p ? MIR_LDBLT : MIR_INSN_BOUND;
  case MIR_FLE: return true_p ? MIR_FBLE : MIR_INSN_BOUND;
  case MIR_DLE: return true_p ? MIR_DBLE : MIR_INSN_BOUND;
  case MIR_LDLE: return true_p ? MIR_LDBLE : MIR_INSN_BOUND;
  case MIR_FGT: return true_p ? MIR_FBGT : MIR_INSN_BOUND;
  case MIR_DGT: return true_p ? MIR_DBGT : MIR_INSN_BOUND;
  case MIR_LDGT: return true_p ? MIR_LDBGT : MIR_INSN_BOUND;
  case MIR_FGE: return true_p ? MIR_FBGE : MIR_INSN_BOUND;
  case MIR_DGE: return true_p ? MIR_DBGE : MIR_INSN_BOUND;
  case MIR_LDGE: return true_p ? MIR_LDBGE : MIR_INSN_BOUND;
  default: return MIR_INSN_BOUND;
  }
}

static bb_insn_t combine_branch_and_cmp (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t def_insn, new_insn, insn = bb_insn->insn;
  bb_t bb = bb_insn->bb;
  bb_insn_t def_bb_insn;
  ssa_edge_t se;
  MIR_insn_code_t code = insn->code;
  MIR_op_t *op_ref;

  if (code != MIR_BT && code != MIR_BF && code != MIR_BTS && code != MIR_BFS) return NULL;
  op_ref = &insn->ops[1];
  if (op_ref->mode != MIR_OP_VAR || (se = op_ref->data) == NULL) return NULL;
  def_bb_insn = se->def;
  def_insn = def_bb_insn->insn;
  if ((code = get_combined_br_code (code == MIR_BT || code == MIR_BTS, def_insn->code))
      == MIR_INSN_BOUND)
    return NULL;
  new_insn = MIR_new_insn (ctx, code, insn->ops[0], def_insn->ops[1], def_insn->ops[2]);
  new_insn->ops[1].data = new_insn->ops[2].data = NULL;
  /* don't use gen_add_insn_before as it checks adding branch after branch: */
  MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
  ssa_delete_insn (gen_ctx, insn);
  bb_insn = add_new_bb_insn (gen_ctx, new_insn, bb, TRUE);
  se = def_insn->ops[1].data;
  if (se != NULL) add_ssa_edge (gen_ctx, se->def, se->def_op_num, bb_insn, 1);
  se = def_insn->ops[2].data;
  if (se != NULL) add_ssa_edge (gen_ctx, se->def, se->def_op_num, bb_insn, 2);
  DEBUG (2, {
    fprintf (debug_file, "      changing to ");
    print_bb_insn (gen_ctx, bb_insn, TRUE);
  });
  ssa_delete_insn_if_dead_p (gen_ctx, def_bb_insn);
  return bb_insn;
}

#ifdef TARGET_ROTL64_UNSPEC
#ifndef TARGET_ROTATE_AMOUNT
#define TARGET_ROTATE_AMOUNT(width, c) (c) /* the unspec's amount: rotl by c */
#endif
/* Rotate idiom: (x << c) | (x >> (W - c)) with an unsigned right shift and
   0 < c < W becomes one target rotate (unspec rotl res, x, c), for targets
   that define TARGET_ROTL64_UNSPEC / TARGET_ROTL32_UNSPEC (amount given by
   TARGET_ROTATE_AMOUNT: x86 takes c for rol, aarch64 W - c for ror).  ^ and + combine
   the halves the same way as |, as their bits never overlap.  Hashes and
   ciphers (SipHash, xxHash, ChaCha) are mostly rotates; without this each
   costs three instructions. */
static int rotate_half_p (gen_ctx_t gen_ctx, MIR_op_t *op_ref, MIR_insn_code_t code,
                          MIR_insn_t *def_ref, int64_t *c) {
  ssa_edge_t se;
  MIR_insn_t def;

  if (op_ref->mode != MIR_OP_VAR || (se = op_ref->data) == NULL) return FALSE;
  def = se->def->insn;
  if (def->code != code || def->ops[1].mode != MIR_OP_VAR) return FALSE;
  if (!get_int_const (gen_ctx, &def->ops[2], c)) return FALSE;
  *def_ref = def;
  return TRUE;
}

static bb_insn_t combine_rotate (gen_ctx_t gen_ctx, bb_insn_t bb_insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_insn_t insn = bb_insn->insn, lsh = NULL, ursh = NULL, new_insn;
  MIR_insn_code_t code = insn->code, lsh_code, ursh_code;
  ssa_edge_t lse, use;
  MIR_reg_t x;
  int64_t c1, c2, width;
  uint64_t unspec_code;
  int i;

  if (code == MIR_OR || code == MIR_XOR || code == MIR_ADD) {
    lsh_code = MIR_LSH;
    ursh_code = MIR_URSH;
    width = 64;
    unspec_code = TARGET_ROTL64_UNSPEC;
  } else if (code == MIR_ORS || code == MIR_XORS || code == MIR_ADDS) {
    lsh_code = MIR_LSHS;
    ursh_code = MIR_URSHS;
    width = 32;
    unspec_code = TARGET_ROTL32_UNSPEC;
  } else {
    return NULL;
  }
  if (insn->ops[0].mode != MIR_OP_VAR) return NULL;
  for (i = 1; i <= 2; i++)
    if (rotate_half_p (gen_ctx, &insn->ops[i], lsh_code, &lsh, &c1)
        && rotate_half_p (gen_ctx, &insn->ops[3 - i], ursh_code, &ursh, &c2))
      break;
  if (i > 2 || c1 <= 0 || c1 >= width || c2 != width - c1) return NULL;
  /* the same value shifted both ways: one SSA var, not a fixed hard reg */
  x = lsh->ops[1].u.var;
  if (ursh->ops[1].u.var != x || x <= MAX_HARD_REG
      || MIR_reg_hard_reg_name (ctx, x - MAX_HARD_REG, func) != NULL)
    return NULL;
  lse = lsh->ops[1].data;
  use = ursh->ops[1].data;
  if ((lse == NULL) != (use == NULL)
      || (lse != NULL && (lse->def != use->def || lse->def_op_num != use->def_op_num)))
    return NULL;
  new_insn = _MIR_new_unspec_insn (ctx, 4, MIR_new_int_op (ctx, (int64_t) unspec_code),
                                   insn->ops[0], /* with its ssa use list */
                                   _MIR_new_var_op (ctx, x),
                                   MIR_new_int_op (ctx, TARGET_ROTATE_AMOUNT (width, c1)));
  gen_add_insn_before (gen_ctx, insn, new_insn);
  if (lse != NULL) add_ssa_edge (gen_ctx, lse->def, lse->def_op_num, new_insn->data, 2);
  insn->ops[0].data = NULL;
  change_ssa_edge_list_def (new_insn->ops[1].data, new_insn->data, 1, MIR_NON_VAR, MIR_NON_VAR);
  ssa_delete_insn (gen_ctx, insn);
  DEBUG (2, {
    fprintf (debug_file, "      changing to ");
    print_bb_insn (gen_ctx, new_insn->data, TRUE);
  });
  ssa_delete_insn_if_dead_p (gen_ctx, lsh->data);
  ssa_delete_insn_if_dead_p (gen_ctx, ursh->data);
  return new_insn->data;
}
#endif

static void ssa_combine (gen_ctx_t gen_ctx) {  // tied reg, alias ???
  MIR_op_t temp_op;
  MIR_insn_t insn;
  bb_insn_t bb_insn, prev_bb_insn, new_bb_insn;
  ssa_edge_t se;
  addr_info_t addr_info;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    DEBUG (2, { fprintf (debug_file, "Processing bb%lu\n", (unsigned long) bb->index); });
    for (bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = prev_bb_insn) {
      prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
      insn = bb_insn->insn;
      /* not all insn is deleted if we use addr defs from other bbs */
      if (ssa_delete_insn_if_dead_p (gen_ctx, bb_insn)) continue;
      if (insn->code == MIR_LABEL || MIR_call_code_p (insn->code)) continue;
      DEBUG (2, {
        fprintf (debug_file, "  combining insn ");
        print_bb_insn (gen_ctx, bb_insn, FALSE);
      });
      if ((new_bb_insn = combine_branch_and_cmp (gen_ctx, bb_insn)) != NULL) {
        bb_insn = new_bb_insn;
        prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
        insn = bb_insn->insn;
      }
#ifdef TARGET_ROTL64_UNSPEC
      if ((new_bb_insn = combine_rotate (gen_ctx, bb_insn)) != NULL) {
        bb_insn = new_bb_insn;
        prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
        insn = bb_insn->insn;
      }
#endif
      for (size_t i = 0; i < insn->nops; i++) {
        if (insn->ops[i].mode != MIR_OP_VAR_MEM) continue;
        /* Indexed mem that survived simplify (rare) keeps its index; folding
           ±const through it trips remove_ssa_edge on sqlite3.c because a
           VAR_MEM operand only stores one SSA edge for both base and index.
           The usual path is mem[addr] after simplify, then update_addr_p. */
        if (insn->ops[i].u.var_mem.index != MIR_NON_VAR) continue;
        if (!update_addr_p (gen_ctx, bb, &insn->ops[i], &temp_op, &addr_info)) continue;
        if (insn->ops[i].data != NULL) remove_ssa_edge (gen_ctx, insn->ops[i].data);
        insn->ops[i].u.var_mem.disp = addr_info.disp;
        insn->ops[i].u.var_mem.base = insn->ops[i].u.var_mem.index = MIR_NON_VAR;
        if (addr_info.base != NULL) {
          insn->ops[i].u.var_mem.base = addr_info.base->u.var;
          if ((se = addr_info.base->data) != NULL)
            add_ssa_edge (gen_ctx, se->def, se->def_op_num, bb_insn, (int) i);
        }
        if (addr_info.index != NULL) {
          insn->ops[i].u.var_mem.index = addr_info.index->u.var;
          if ((se = addr_info.index->data) != NULL)
            add_ssa_edge_dup (gen_ctx, se->def, se->def_op_num, bb_insn, (int) i);
        }
        insn->ops[i].u.var_mem.scale = addr_info.scale;
        DEBUG (2, {
          fprintf (debug_file, "    changing mem op %lu to ", (unsigned long) i);
          print_insn (gen_ctx, insn, TRUE);
        });
      }
    }
  }
}

/* New Page */

/* Live and live range analysis: */

#define live_in in
#define live_out out
#define live_kill kill
#define live_gen gen

typedef struct lr_bb *lr_bb_t;
struct lr_bb {
  bb_t bb;
  lr_bb_t next;
};

typedef struct live_range *live_range_t; /* vars */
struct live_range {
  lr_bb_t lr_bb; /* first BB which is entirely in this range, NULL otherwise */
  int start, finish;
  int ref_cost;
  /* to smaller start and finish, but still this start can be equal to the next finish: */
  live_range_t next;
};

DEF_VARR (live_range_t);
DEF_VARR (MIR_reg_t);

struct lr_ctx {
  int ssa_live_info_p;                    /* TRUE if found PHIs */
  int scan_vars_num;                      /* vars considered for live analysis: 0 means all vars */
  VARR (int) * var_to_scan_var_map;       /* if var is less than the map size: its live_var or -1 */
  VARR (MIR_reg_t) * scan_var_to_var_map; /* of size scan_vars_num */
  live_range_t free_lr_list;
  lr_bb_t free_lr_bb_list;
  int curr_point;
  bitmap_t live_vars, referenced_vars;
  bitmap_t points_with_born_vars, points_with_dead_vars, points_with_born_or_dead_vars;
  VARR (live_range_t) * var_live_ranges;
  VARR (int) * point_map;
};

#define ssa_live_info_p gen_ctx->lr_ctx->ssa_live_info_p
#define scan_vars_num gen_ctx->lr_ctx->scan_vars_num
#define var_to_scan_var_map gen_ctx->lr_ctx->var_to_scan_var_map
#define scan_var_to_var_map gen_ctx->lr_ctx->scan_var_to_var_map
#define free_lr_list gen_ctx->lr_ctx->free_lr_list
#define free_lr_bb_list gen_ctx->lr_ctx->free_lr_bb_list
#define curr_point gen_ctx->lr_ctx->curr_point
#define live_vars gen_ctx->lr_ctx->live_vars
#define referenced_vars gen_ctx->lr_ctx->referenced_vars
#define points_with_born_vars gen_ctx->lr_ctx->points_with_born_vars
#define points_with_dead_vars gen_ctx->lr_ctx->points_with_dead_vars
#define points_with_born_or_dead_vars gen_ctx->lr_ctx->points_with_born_or_dead_vars
#define var_live_ranges gen_ctx->lr_ctx->var_live_ranges
#define point_map gen_ctx->lr_ctx->point_map

static int var_to_scan_var (gen_ctx_t gen_ctx, MIR_reg_t var) {
  if (scan_vars_num == 0) return (int) var;
  if (VARR_LENGTH (int, var_to_scan_var_map) <= var) return -1;
  return VARR_GET (int, var_to_scan_var_map, var);
}

static MIR_reg_t scan_var_to_var (gen_ctx_t gen_ctx, int scan_var) {
  if (scan_vars_num == 0) return (MIR_reg_t) scan_var;
  gen_assert (scan_var >= 0 && (int) VARR_LENGTH (MIR_reg_t, scan_var_to_var_map) > scan_var);
  return VARR_GET (MIR_reg_t, scan_var_to_var_map, scan_var);
}

/* Life analysis */
static void live_con_func_0 (bb_t bb MIR_UNUSED) {}

static int live_con_func_n (gen_ctx_t gen_ctx, bb_t bb) {
  MIR_op_t *op_ref;
  bb_insn_t bb_insn;
  edge_t e, e2;
  int n, change_p = FALSE;

  for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e)) {
    change_p |= bitmap_ior (bb->live_out, bb->live_out, e->dst->live_in);
    if (ssa_live_info_p) {
      for (bb_insn = DLIST_HEAD (bb_insn_t, e->dst->bb_insns); bb_insn != NULL;
           bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
        if (bb_insn->insn->code != MIR_LABEL) break;
      if (bb_insn == NULL || bb_insn->insn->code != MIR_PHI) continue; /* no phis in dst */
      for (n = 1, e2 = DLIST_HEAD (in_edge_t, e->dst->in_edges); e2 != NULL;
           e2 = DLIST_NEXT (in_edge_t, e2), n++)
        if (e2 == e) break;
      gen_assert (e2 == e);
      for (;;) {
        op_ref = &bb_insn->insn->ops[n];
        if (op_ref->mode == MIR_OP_VAR)
          change_p |= bitmap_set_bit_p (bb->live_out, var_to_scan_var (gen_ctx, op_ref->u.var));
        if ((bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) == NULL || bb_insn->insn->code != MIR_PHI)
          break;
      }
    }
  }
  return change_p;
}

static int live_trans_func (gen_ctx_t gen_ctx MIR_UNUSED, bb_t bb) {
  return bitmap_ior_and_compl (bb->live_in, bb->live_gen, bb->live_out, bb->live_kill);
}

static int bb_loop_level (bb_t bb) {
  loop_node_t loop_node;
  int level = -1;

  for (loop_node = bb->loop_node; loop_node->parent != NULL; loop_node = loop_node->parent) level++;
  gen_assert (level >= 0);
  return level;
}

static void increase_pressure (int int_p, bb_t bb, int *int_pressure, int *fp_pressure) {
  if (int_p) {
    if (bb->max_int_pressure < ++(*int_pressure)) bb->max_int_pressure = *int_pressure;
  } else {
    if (bb->max_fp_pressure < ++(*fp_pressure)) bb->max_fp_pressure = *fp_pressure;
  }
}

static int int_var_type_p (gen_ctx_t gen_ctx, MIR_reg_t var) {
  if (var <= MAX_HARD_REG) return target_hard_reg_type_ok_p (var, MIR_T_I32);
  return MIR_int_type_p (MIR_reg_type (gen_ctx->ctx, var - MAX_HARD_REG, curr_func_item->u.func));
}

static MIR_insn_t initiate_bb_live_info (gen_ctx_t gen_ctx, MIR_insn_t bb_tail_insn, int freq_p) {
  bb_t bb = get_insn_bb (gen_ctx, bb_tail_insn);
  MIR_insn_t insn;
  long bb_freq;
  MIR_reg_t var, early_clobbered_hard_reg1, early_clobbered_hard_reg2;
  int scan_var, op_num, int_p = FALSE;
  int bb_int_pressure, bb_fp_pressure;
  reg_info_t *reg_infos;
  insn_var_iterator_t insn_var_iter;
  bitmap_t global_hard_regs
    = _MIR_get_module_global_var_hard_regs (gen_ctx->ctx, curr_func_item->module);

  reg_infos = VARR_ADDR (reg_info_t, curr_cfg->reg_info);
  bb_freq = 1;
  if (optimize_level != 0 && freq_p)
    for (int i = bb_loop_level (bb); i > 0; i--)
      if (bb_freq < LONG_MAX / 8) bb_freq *= LOOP_COST_FACTOR;
  bb->max_int_pressure = bb_int_pressure = bb->max_fp_pressure = bb_fp_pressure = 0;
  for (insn = bb_tail_insn; insn != NULL && get_insn_bb (gen_ctx, insn) == bb;
       insn = DLIST_PREV (MIR_insn_t, insn)) {
    if (insn->code == MIR_PHI) {
      ssa_live_info_p = TRUE;
      var = insn->ops[0].u.var;
      if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
      if (bitmap_clear_bit_p (bb->live_gen, scan_var) && optimize_level != 0)
        (int_var_type_p (gen_ctx, var) ? bb_int_pressure-- : bb_fp_pressure--);
      bitmap_set_bit_p (bb->live_kill, scan_var);
      continue;
    }
    if (MIR_call_code_p (insn->code) && scan_vars_num == 0) {
      bitmap_ior (bb->live_kill, bb->live_kill, call_used_hard_regs[MIR_T_UNDEF]);
      if (global_hard_regs != NULL)
        bitmap_ior_and_compl (bb->live_gen, global_hard_regs, bb->live_gen,
                              call_used_hard_regs[MIR_T_UNDEF]);
      else
        bitmap_and_compl (bb->live_gen, bb->live_gen, call_used_hard_regs[MIR_T_UNDEF]);
    }
    FOREACH_OUT_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) { /* output vars */
      if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
      if (bitmap_clear_bit_p (bb->live_gen, scan_var) && optimize_level != 0)
        (int_var_type_p (gen_ctx, var) ? bb_int_pressure-- : bb_fp_pressure--);
      bitmap_set_bit_p (bb->live_kill, scan_var);
      if (freq_p && var > MAX_HARD_REG)
        reg_infos[var].freq
          = reg_infos[var].freq < LONG_MAX - bb_freq ? reg_infos[var].freq + bb_freq : LONG_MAX;
    }
    FOREACH_IN_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) { /* input vars */
      if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
      if (bitmap_set_bit_p (bb->live_gen, scan_var) && optimize_level != 0)
        increase_pressure (int_var_type_p (gen_ctx, var), bb, &bb_int_pressure, &bb_fp_pressure);
      if (freq_p && var > MAX_HARD_REG)
        reg_infos[var].freq
          = reg_infos[var].freq < LONG_MAX - bb_freq ? reg_infos[var].freq + bb_freq : LONG_MAX;
    }
    if (scan_vars_num != 0) continue;
    target_get_early_clobbered_hard_regs (insn, &early_clobbered_hard_reg1,
                                          &early_clobbered_hard_reg2);
    if (early_clobbered_hard_reg1 != MIR_NON_VAR) {
      if (optimize_level != 0) {
        int_p = int_var_type_p (gen_ctx, early_clobbered_hard_reg1);
        increase_pressure (int_p, bb, &bb_int_pressure, &bb_fp_pressure);
      }
      bitmap_clear_bit_p (bb->live_gen, early_clobbered_hard_reg1);
      bitmap_set_bit_p (bb->live_kill, early_clobbered_hard_reg1);
      if (optimize_level != 0) (int_p ? bb_int_pressure-- : bb_fp_pressure--);
    }
    if (early_clobbered_hard_reg2 != MIR_NON_VAR) {
      if (optimize_level != 0) {
        int_p = int_var_type_p (gen_ctx, early_clobbered_hard_reg2);
        increase_pressure (int_p, bb, &bb_int_pressure, &bb_fp_pressure);
      }
      bitmap_clear_bit_p (bb->live_gen, early_clobbered_hard_reg2);
      bitmap_set_bit_p (bb->live_kill, early_clobbered_hard_reg2);
      if (optimize_level != 0) (int_p ? bb_int_pressure-- : bb_fp_pressure--);
    }
    if (MIR_call_code_p (insn->code)) {
      bitmap_t reg_args;

      if (optimize_level != 0)
        bitmap_ior (bb->live_gen, bb->live_gen, ((bb_insn_t) insn->data)->call_hard_reg_args);
      else if ((reg_args = ((insn_data_t) insn->data)->u.call_hard_reg_args) != NULL)
        bitmap_ior (bb->live_gen, bb->live_gen, reg_args);
    }
  }
  return insn;
}

static void initiate_live_info (gen_ctx_t gen_ctx, int freq_p) {
  MIR_reg_t max_var, n;
  reg_info_t ri;
  bitmap_t global_hard_regs
    = _MIR_get_module_global_var_hard_regs (gen_ctx->ctx, curr_func_item->module);

  VARR_TRUNC (reg_info_t, curr_cfg->reg_info, 0);
  max_var = get_max_var (gen_ctx);
  for (n = 0; n <= max_var; n++) {
    ri.freq = 0;
    ri.live_length = 0;
    VARR_PUSH (reg_info_t, curr_cfg->reg_info, ri);
  }
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    gen_assert (bb != NULL && bb->live_in != NULL && bb->live_out != NULL && bb->live_gen != NULL
                && bb->live_kill != NULL);
    bitmap_clear (bb->live_in);
    bitmap_clear (bb->live_out);
    bitmap_clear (bb->live_gen);
    bitmap_clear (bb->live_kill);
  }
  if (global_hard_regs != NULL && scan_vars_num == 0) /* exit bb */
    bitmap_copy (DLIST_EL (bb_t, curr_cfg->bbs, 1)->live_out, global_hard_regs);
  for (MIR_insn_t tail = DLIST_TAIL (MIR_insn_t, curr_func_item->u.func->insns); tail != NULL;)
    tail = initiate_bb_live_info (gen_ctx, tail, freq_p);
}

static void update_bb_pressure (gen_ctx_t gen_ctx) {
  size_t nel;
  bitmap_iterator_t bi;

  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    int int_pressure = bb->max_int_pressure, fp_pressure = bb->max_fp_pressure;

    FOREACH_BITMAP_BIT (bi, bb->live_out, nel) {
      increase_pressure (int_var_type_p (gen_ctx, (MIR_reg_t) nel), bb, &int_pressure,
                         &fp_pressure);
    }
  }
}

static void calculate_func_cfg_live_info (gen_ctx_t gen_ctx, int freq_p) {
  double _pt;
  ssa_live_info_p = FALSE;
  _pt = real_usec_time ();
  initiate_live_info (gen_ctx, freq_p);
  gen_profile_mark ("  live.initiate", _pt);
  _pt = real_usec_time ();
  solve_dataflow (gen_ctx, FALSE, live_con_func_0, live_con_func_n, live_trans_func);
  gen_profile_mark ("  live.solve_dataflow", _pt);
  if (optimize_level != 0) update_bb_pressure (gen_ctx);
}

static void consider_all_live_vars (gen_ctx_t gen_ctx) { scan_vars_num = 0; }

#ifndef MIR_MAX_COALESCE_VARS
#define MIR_MAX_COALESCE_VARS 10000 /* 10K means about 8MB for conflict matrix */
#endif

static void collect_scan_var (gen_ctx_t gen_ctx, MIR_reg_t var) {
  if (!bitmap_set_bit_p (temp_bitmap, var)) return;
  if (scan_vars_num >= MIR_MAX_COALESCE_VARS) return;
  while (VARR_LENGTH (int, var_to_scan_var_map) <= var) VARR_PUSH (int, var_to_scan_var_map, -1);
  VARR_PUSH (MIR_reg_t, scan_var_to_var_map, var);
  VARR_SET (int, var_to_scan_var_map, var, scan_vars_num++);
}

static void scan_collected_moves (gen_ctx_t gen_ctx);

static int consider_move_vars_only (gen_ctx_t gen_ctx) {
  VARR_TRUNC (int, var_to_scan_var_map, 0);
  VARR_TRUNC (MIR_reg_t, scan_var_to_var_map, 0);
  bitmap_clear (temp_bitmap);
  scan_vars_num = 0;
  scan_collected_moves (gen_ctx);
  return scan_vars_num > 0 && scan_vars_num < MIR_MAX_COALESCE_VARS;
}

static void add_bb_insn_dead_vars (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_insn_t insn;
  bb_insn_t bb_insn, prev_bb_insn;
  MIR_reg_t var, early_clobbered_hard_reg1, early_clobbered_hard_reg2;
  int scan_var, op_num;
  bitmap_t live;
  insn_var_iterator_t insn_var_iter;

  /* we need all var analysis and bb insns to keep dead var info */
  gen_assert (optimize_level > 0);
  live = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bitmap_copy (live, bb->live_out);
    for (bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = prev_bb_insn) {
      prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
      clear_bb_insn_dead_vars (gen_ctx, bb_insn);
      insn = bb_insn->insn;
      FOREACH_OUT_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
        if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
        bitmap_clear_bit_p (live, scan_var);
      }
      if (scan_vars_num == 0 && MIR_call_code_p (insn->code))
        bitmap_and_compl (live, live, call_used_hard_regs[MIR_T_UNDEF]);
      FOREACH_IN_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
        if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
        if (bitmap_set_bit_p (live, scan_var)) add_bb_insn_dead_var (gen_ctx, bb_insn, var);
      }
      if (scan_vars_num != 0) continue;
      target_get_early_clobbered_hard_regs (insn, &early_clobbered_hard_reg1,
                                            &early_clobbered_hard_reg2);
      if (early_clobbered_hard_reg1 != MIR_NON_VAR)
        bitmap_clear_bit_p (live, early_clobbered_hard_reg1);
      if (early_clobbered_hard_reg2 != MIR_NON_VAR)
        bitmap_clear_bit_p (live, early_clobbered_hard_reg2);
      if (MIR_call_code_p (insn->code)) bitmap_ior (live, live, bb_insn->call_hard_reg_args);
    }
  }
  bitmap_destroy (live);
}

#if !MIR_NO_GEN_DEBUG
static void output_bb_border_live_info (gen_ctx_t gen_ctx, bb_t bb) {
  MIR_reg_t *map = scan_vars_num == 0 ? NULL : VARR_ADDR (MIR_reg_t, scan_var_to_var_map);
  output_bitmap (gen_ctx, "  live_in:", bb->live_in, TRUE, map);
  output_bitmap (gen_ctx, "  live_out:", bb->live_out, TRUE, map);
}

static void output_bb_live_info (gen_ctx_t gen_ctx, bb_t bb) {
  MIR_reg_t *map = scan_vars_num == 0 ? NULL : VARR_ADDR (MIR_reg_t, scan_var_to_var_map);
  output_bb_border_live_info (gen_ctx, bb);
  output_bitmap (gen_ctx, "  live_gen:", bb->live_gen, TRUE, map);
  output_bitmap (gen_ctx, "  live_kill:", bb->live_kill, TRUE, map);
}
#endif

static void print_live_info (gen_ctx_t gen_ctx, const char *title, int dead_var_p, int pressure_p) {
  DEBUG (2, {
    if (dead_var_p) add_bb_insn_dead_vars (gen_ctx);
    fprintf (debug_file, "+++++++++++++%s:\n", title);
    print_loop_tree (gen_ctx, TRUE);
    print_CFG (gen_ctx, TRUE, pressure_p, TRUE, TRUE, output_bb_live_info);
  });
}

#undef live_kill
#undef live_gen

static lr_bb_t create_lr_bb (gen_ctx_t gen_ctx, bb_t bb, lr_bb_t next) {
  lr_bb_t lr_bb;
  if ((lr_bb = free_lr_bb_list) != NULL) {
    free_lr_bb_list = free_lr_bb_list->next;
  } else {
    lr_bb = gen_malloc (gen_ctx, sizeof (struct lr_bb));
  }
  lr_bb->bb = bb;
  lr_bb->next = next;
  return lr_bb;
}

static void free_lr_bbs (gen_ctx_t gen_ctx, lr_bb_t list) {
  for (lr_bb_t lr_bb = list; lr_bb != NULL; lr_bb = list) {
    list = lr_bb->next;
    lr_bb->next = free_lr_bb_list;
    free_lr_bb_list = lr_bb;
  }
}

static void init_lr_bbs (gen_ctx_t gen_ctx) { free_lr_bb_list = NULL; }
static void finish_lr_bbs (gen_ctx_t gen_ctx) {
  for (lr_bb_t lr_bb = free_lr_bb_list; lr_bb != NULL; lr_bb = free_lr_bb_list) {
    free_lr_bb_list = lr_bb->next;
    gen_free (gen_ctx, lr_bb);
  }
}

static void free_one_live_range (gen_ctx_t gen_ctx, live_range_t lr) {
  free_lr_bbs (gen_ctx, lr->lr_bb);
  lr->next = free_lr_list;
  free_lr_list = lr;
}

static void free_live_ranges (gen_ctx_t gen_ctx, live_range_t list) {
  for (live_range_t lr = list; lr != NULL; lr = list) {
    list = lr->next;
    free_one_live_range (gen_ctx, lr);
  }
}

static live_range_t create_live_range (gen_ctx_t gen_ctx, int start, int finish,
                                       live_range_t next) {
  live_range_t lr;
  if ((lr = free_lr_list) != NULL) {
    free_lr_list = free_lr_list->next;
  } else {
    lr = gen_malloc (gen_ctx, sizeof (struct live_range));
  }
  gen_assert (start >= 0);
  gen_assert (finish < 0 || start <= finish);
  lr->start = start;
  lr->finish = finish;
  lr->ref_cost = 1;
  lr->next = next;
  lr->lr_bb = NULL;
  return lr;
}

static void move_lr_bbs (live_range_t from, live_range_t to) {
  lr_bb_t lr_bb, next_lr_bb;
  for (lr_bb = from->lr_bb; lr_bb != NULL; lr_bb = from->lr_bb) {
    next_lr_bb = lr_bb->next;
    lr_bb->next = to->lr_bb;
    to->lr_bb = lr_bb;
    from->lr_bb = next_lr_bb;
  }
}

static void init_lrs (gen_ctx_t gen_ctx) { free_lr_list = NULL; }
static void finish_lrs (gen_ctx_t gen_ctx) {
  for (live_range_t lr = free_lr_list; lr != NULL; lr = free_lr_list) {
    free_lr_list = lr->next;
    gen_free (gen_ctx, lr);
  }
}

static inline int make_var_dead (gen_ctx_t gen_ctx, MIR_reg_t var, int scan_var, int point,
                                 int insn_p) {
  live_range_t lr;
  if (insn_p && scan_vars_num == 0) bitmap_set_bit_p (referenced_vars, var);
  lr = VARR_GET (live_range_t, var_live_ranges, var);
  if (bitmap_clear_bit_p (live_vars, scan_var)) {
    lr->finish = point;
  } else {
    /* insn with unused result: result still needs a hard register */
    VARR_SET (live_range_t, var_live_ranges, var, create_live_range (gen_ctx, point, point, lr));
  }
  return TRUE;
}

static inline int make_var_live (gen_ctx_t gen_ctx, MIR_reg_t var, int scan_var, int point,
                                 int insn_p) {
  live_range_t lr;
  lr = VARR_GET (live_range_t, var_live_ranges, var);
  if (insn_p && scan_vars_num == 0) bitmap_set_bit_p (referenced_vars, var);
  if (!bitmap_set_bit_p (live_vars, scan_var)) return FALSE;
  /* Always start new live range for starting living at bb end or if
     the last live range is covering a whole bb.

     Exception: simplified RA (O0/O1, no live-range splitting) does not use
     lr_bb whole-BB markers.  Forcing a fresh range at every BB boundary on a
     function with tens of thousands of BBs creates tens of millions of range
     objects (e.g. c2mir's check: ~70M ranges, multi-GB, ~50s just to build and
     shrink).  Re-open a contiguous prior range instead. */
  if (!insn_p && optimize_level < 2 && lr != NULL && lr->lr_bb == NULL
      && (lr->finish == point || lr->finish + 1 == point)) {
    lr->finish = -1;
    return TRUE;
  }
  if (!insn_p || lr == NULL || lr->lr_bb != NULL
      || (lr->finish != point && lr->finish + 1 != point)) {
    VARR_SET (live_range_t, var_live_ranges, var, create_live_range (gen_ctx, point, -1, lr));
  }
  return TRUE;
}

static void add_lr_bb (gen_ctx_t gen_ctx, MIR_reg_t var, bb_t bb) {
  live_range_t lr = VARR_GET (live_range_t, var_live_ranges, var);
  gen_assert (lr != NULL && lr->lr_bb == NULL);
  lr->lr_bb = create_lr_bb (gen_ctx, bb, NULL);
}

#if !MIR_NO_GEN_DEBUG
static void print_live_range (gen_ctx_t gen_ctx, live_range_t lr) {
  fprintf (debug_file, " [%d..%d]", lr->start, lr->finish);
  if (lr->lr_bb == NULL) return;
  for (lr_bb_t lr_bb = lr->lr_bb; lr_bb != NULL; lr_bb = lr_bb->next)
    fprintf (debug_file, "%cbb%lu", lr_bb == lr->lr_bb ? '(' : ' ',
             (long unsigned) lr_bb->bb->index);
  fprintf (debug_file, ")");
}

static void print_live_ranges (gen_ctx_t gen_ctx, live_range_t lr) {
  for (; lr != NULL; lr = lr->next) print_live_range (gen_ctx, lr);
  fprintf (debug_file, "\n");
}

static void print_all_live_ranges (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  live_range_t lr;

  fprintf (debug_file, "+++++++++++++Live ranges:\n");
  for (size_t i = 0; i < VARR_LENGTH (live_range_t, var_live_ranges); i++) {
    if ((lr = VARR_GET (live_range_t, var_live_ranges, i)) == NULL) continue;
    fprintf (debug_file, "%lu", (unsigned long) i);
    if (scan_vars_num != 0)
      fprintf (debug_file, " (%lu)", (unsigned long) var_to_scan_var (gen_ctx, (MIR_reg_t) i));
    if (i > MAX_HARD_REG)
      fprintf (debug_file, " (%s:%s)",
               MIR_type_str (ctx, MIR_reg_type (ctx, (MIR_reg_t) (i - MAX_HARD_REG),
                                                curr_func_item->u.func)),
               MIR_reg_name (ctx, (MIR_reg_t) (i - MAX_HARD_REG), curr_func_item->u.func));
    fprintf (debug_file, ":");
    print_live_ranges (gen_ctx, lr);
  }
}
#endif

static void shrink_live_ranges (gen_ctx_t gen_ctx) {
  size_t p;
  long int pn, rn, old_rn;
  live_range_t lr, prev_lr, next_lr;
  int born_p, dead_p, prev_dead_p;
  bitmap_iterator_t bi;

  bitmap_clear (points_with_born_vars);
  bitmap_clear (points_with_dead_vars);
  for (size_t i = 0; i < VARR_LENGTH (live_range_t, var_live_ranges); i++) {
    for (lr = VARR_GET (live_range_t, var_live_ranges, i); lr != NULL; lr = lr->next) {
      gen_assert (lr->start <= lr->finish);
      bitmap_set_bit_p (points_with_born_vars, lr->start);
      bitmap_set_bit_p (points_with_dead_vars, lr->finish);
    }
  }

  VARR_TRUNC (int, point_map, 0);
  for (int i = 0; i <= curr_point; i++) VARR_PUSH (int, point_map, 0);
  bitmap_ior (points_with_born_or_dead_vars, points_with_born_vars, points_with_dead_vars);
  pn = -1;
  prev_dead_p = TRUE;
  FOREACH_BITMAP_BIT (bi, points_with_born_or_dead_vars, p) {
    born_p = bitmap_bit_p (points_with_born_vars, p);
    dead_p = bitmap_bit_p (points_with_dead_vars, p);
    assert (born_p || dead_p);
    if (!prev_dead_p || !born_p) /* 1st point is always a born */
      VARR_SET (int, point_map, p, pn);
    else
      VARR_SET (int, point_map, p, ++pn);
    prev_dead_p = dead_p;
  }
  pn++;

  old_rn = rn = 0;
  for (size_t i = 0; i < VARR_LENGTH (live_range_t, var_live_ranges); i++) {
    for (lr = VARR_GET (live_range_t, var_live_ranges, i), prev_lr = NULL; lr != NULL;
         lr = next_lr) {
      old_rn++;
      next_lr = lr->next;
      lr->start = VARR_GET (int, point_map, lr->start);
      lr->finish = VARR_GET (int, point_map, lr->finish);
      if (prev_lr == NULL || (prev_lr->start != lr->finish && prev_lr->start != lr->finish + 1)
          || (prev_lr->lr_bb != NULL && lr->lr_bb == NULL)
          || (prev_lr->lr_bb == NULL && lr->lr_bb != NULL)) {
        rn++;
        prev_lr = lr;
        continue;
      }
      prev_lr->start = lr->start;
      prev_lr->next = next_lr;
      move_lr_bbs (lr, prev_lr);
      free_one_live_range (gen_ctx, lr);
    }
  }
  DEBUG (2, {
    fprintf (debug_file, "Compressing live range points: from %d to %ld - %ld%%\n", curr_point, pn,
             curr_point == 0 ? 100 : 100 * pn / curr_point);
    if (rn != old_rn)
      fprintf (debug_file, "Compressing live ranges: from %ld to %ld - %ld%%\n", old_rn, rn,
               rn == 0 ? 100 : 100 * rn / old_rn);
  });
  curr_point = pn;
  DEBUG (2, {
    fprintf (debug_file, "Ranges after the compression:\n");
    print_all_live_ranges (gen_ctx);
  });
}

#define spill_gen gen   /* pseudo regs fully spilled in BB */
#define spill_kill kill /* pseudo regs referenced in the BB */

static void process_bb_ranges (gen_ctx_t gen_ctx, bb_t bb, MIR_insn_t start_insn,
                               MIR_insn_t tail_insn) {
  MIR_reg_t var, reg, early_clobbered_hard_reg1, early_clobbered_hard_reg2;
  size_t nel;
  int scan_var, op_num, incr_p;
  bitmap_iterator_t bi;
  insn_var_iterator_t insn_var_iter;

  DEBUG (2, {
    fprintf (debug_file, "  ------BB%u end: point=%d\n", (unsigned) bb->index, curr_point);
  });
  bitmap_clear (referenced_vars);
  bitmap_clear (live_vars);
  if (bb->live_out != NULL) FOREACH_BITMAP_BIT (bi, bb->live_out, nel) {
      make_var_live (gen_ctx, scan_var_to_var (gen_ctx, (int) nel), (int) nel, curr_point, FALSE);
    }
  for (MIR_insn_t insn = tail_insn;; insn = DLIST_PREV (MIR_insn_t, insn)) {
    DEBUG (2, {
      fprintf (debug_file, "  p%-5d", curr_point);
      MIR_output_insn (gen_ctx->ctx, debug_file, insn, curr_func_item->u.func, TRUE);
    });
    if (insn->code == MIR_PHI) {
      if ((scan_var = var_to_scan_var (gen_ctx, insn->ops[0].u.var)) >= 0) {
        make_var_dead (gen_ctx, insn->ops[0].u.var, scan_var, curr_point, TRUE);
        curr_point++;
      }
      if (insn == start_insn) break;
      continue;
    }
    incr_p = FALSE;
    FOREACH_OUT_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
      if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
      incr_p |= make_var_dead (gen_ctx, var, scan_var, curr_point, TRUE);
    }
    if (scan_vars_num == 0 && MIR_call_code_p (insn->code)) {
      if (incr_p) curr_point++;
      incr_p = FALSE;
      FOREACH_BITMAP_BIT (bi, call_used_hard_regs[MIR_T_UNDEF], nel) {
        make_var_dead (gen_ctx, (MIR_reg_t) nel, (int) nel, curr_point, TRUE);
        incr_p = TRUE;
      }
      bitmap_t args = (optimize_level > 0 ? ((bb_insn_t) insn->data)->call_hard_reg_args
                                          : ((insn_data_t) insn->data)->u.call_hard_reg_args);
      if (args != NULL) {
        FOREACH_BITMAP_BIT (bi, args, nel) {
          make_var_live (gen_ctx, (MIR_reg_t) nel, (int) nel, curr_point, TRUE);
        }
      }
      /* Bulk: call_crossed_regs |= (live_vars without hard regs).  Per-bit walks
         were O(live_pseudos) per call and dominated RA on huge funcs. */
      bitmap_copy (temp_bitmap, live_vars);
      bitmap_clear_bit_range_p (temp_bitmap, 0, (size_t) MAX_HARD_REG + 1);
      bitmap_ior (curr_cfg->call_crossed_regs, curr_cfg->call_crossed_regs, temp_bitmap);
    }
    if (incr_p) curr_point++;
    incr_p = FALSE;
    FOREACH_IN_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
      if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
      incr_p |= make_var_live (gen_ctx, var, scan_var, curr_point, TRUE);
    }
    if (scan_vars_num == 0) {
      target_get_early_clobbered_hard_regs (insn, &early_clobbered_hard_reg1,
                                            &early_clobbered_hard_reg2);
      if ((reg = early_clobbered_hard_reg1) != MIR_NON_VAR) {
        incr_p |= make_var_live (gen_ctx, reg, (int) reg, curr_point, TRUE);
        incr_p |= make_var_dead (gen_ctx, reg, (int) reg, curr_point, TRUE);
      }
      if ((reg = early_clobbered_hard_reg2) != MIR_NON_VAR) {
        incr_p |= make_var_live (gen_ctx, reg, (int) reg, curr_point, TRUE);
        incr_p |= make_var_dead (gen_ctx, reg, (int) reg, curr_point, TRUE);
      }
    }
    if (incr_p) curr_point++;
    if (insn == start_insn) break;
  }
  gen_assert (bitmap_equal_p (bb->live_in, live_vars));
  FOREACH_BITMAP_BIT (bi, bb->live_in, nel) {
    make_var_dead (gen_ctx, scan_var_to_var (gen_ctx, (int) nel), (int) nel, curr_point, FALSE);
    /* lr_bb whole-BB markers are only consumed by live-range splitting (O2+). */
    if (scan_vars_num == 0 && !bitmap_bit_p (referenced_vars, nel) && optimize_level >= 2)
      add_lr_bb (gen_ctx, (MIR_reg_t) nel, bb);
  }
  if (scan_vars_num == 0) { /* setup spill info for RA */
    bitmap_clear (bb->spill_gen);
    bitmap_clear (bb->spill_kill);
    FOREACH_BITMAP_BIT (bi, referenced_vars, nel) {
      if (nel > MAX_HARD_REG) bitmap_set_bit_p (bb->spill_kill, nel);
    }
  }
  if (!bitmap_empty_p (bb->live_in)) curr_point++;
}

#undef spill_gen
#undef spill_kill

static void build_live_ranges (gen_ctx_t gen_ctx) {
  size_t i;
  MIR_reg_t max_var;
  MIR_insn_t insn, next_insn, head_insn;
  bb_t bb;
  double _pt;

  curr_point = 0;
  max_var = get_max_var (gen_ctx);
  gen_assert (VARR_LENGTH (live_range_t, var_live_ranges) == 0);
  for (i = 0; i <= max_var; i++) VARR_PUSH (live_range_t, var_live_ranges, NULL);
  _pt = real_usec_time ();
  if (optimize_level == 0) {
    for (head_insn = insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
         insn = next_insn) {
      next_insn = DLIST_NEXT (MIR_insn_t, insn);
      bb = get_insn_bb (gen_ctx, head_insn);
      if (next_insn == NULL || bb != get_insn_bb (gen_ctx, next_insn)) {
        process_bb_ranges (gen_ctx, bb, head_insn, insn);
        head_insn = next_insn;
      }
    }
  } else {
    VARR_TRUNC (bb_t, worklist, 0);
    for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
      VARR_PUSH (bb_t, worklist, bb);
    if (optimize_level <= 1) /* arrange BBs in PO (post order) for more compact ranges: */
      qsort (VARR_ADDR (bb_t, worklist), VARR_LENGTH (bb_t, worklist),
             sizeof (VARR_ADDR (bb_t, worklist)[0]), post_cmp);
    for (i = 0; i < VARR_LENGTH (bb_t, worklist); i++) {
      bb = VARR_GET (bb_t, worklist, i);
      if (DLIST_HEAD (bb_insn_t, bb->bb_insns) == NULL) continue;
      process_bb_ranges (gen_ctx, bb, DLIST_HEAD (bb_insn_t, bb->bb_insns)->insn,
                         DLIST_TAIL (bb_insn_t, bb->bb_insns)->insn);
    }
  }
  gen_profile_mark ("  RA.lr.process_bbs", _pt);
  if (gen_profile_enabled ()) {
    size_t n_ranges = 0;
    for (i = 0; i < VARR_LENGTH (live_range_t, var_live_ranges); i++)
      for (live_range_t lr = VARR_GET (live_range_t, var_live_ranges, i); lr != NULL; lr = lr->next)
        n_ranges++;
    fprintf (stderr, "  PROF   raw_points=%d raw_ranges=%zu\n", curr_point, n_ranges);
    fflush (stderr);
  }
  DEBUG (2, { print_all_live_ranges (gen_ctx); });
  _pt = real_usec_time ();
  shrink_live_ranges (gen_ctx);
  gen_profile_mark ("  RA.lr.shrink", _pt);
}

static void free_func_live_ranges (gen_ctx_t gen_ctx) {
  size_t i;

  for (i = 0; i < VARR_LENGTH (live_range_t, var_live_ranges); i++)
    free_live_ranges (gen_ctx, VARR_GET (live_range_t, var_live_ranges, i));
  VARR_TRUNC (live_range_t, var_live_ranges, 0);
}

static void init_live_ranges (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  gen_ctx->lr_ctx = gen_malloc (gen_ctx, sizeof (struct lr_ctx));
  VARR_CREATE (int, var_to_scan_var_map, alloc, 0);
  VARR_CREATE (MIR_reg_t, scan_var_to_var_map, alloc, 0);
  init_lr_bbs (gen_ctx);
  init_lrs (gen_ctx);
  VARR_CREATE (live_range_t, var_live_ranges, alloc, 0);
  VARR_CREATE (int, point_map, alloc, 1024);
  live_vars = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  referenced_vars = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  points_with_born_vars = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  points_with_dead_vars = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  points_with_born_or_dead_vars = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
}

static void finish_live_ranges (gen_ctx_t gen_ctx) {
  VARR_DESTROY (live_range_t, var_live_ranges);
  VARR_DESTROY (int, point_map);
  bitmap_destroy (live_vars);
  bitmap_destroy (referenced_vars);
  bitmap_destroy (points_with_born_vars);
  bitmap_destroy (points_with_dead_vars);
  bitmap_destroy (points_with_born_or_dead_vars);
  finish_lrs (gen_ctx);
  finish_lr_bbs (gen_ctx);
  VARR_DESTROY (int, var_to_scan_var_map);
  VARR_DESTROY (MIR_reg_t, scan_var_to_var_map);
  gen_free (gen_ctx, gen_ctx->lr_ctx);
  gen_ctx->lr_ctx = NULL;
}

/* New page */

/* Jump optimizations */

/* Remove empty blocks, branches to next insn, change branches to
   jumps.  ??? consider switch as a branch. */
static void jump_opt (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_t bb, next_bb;
  int maybe_unreachable_bb_p = FALSE;
  long bb_deleted_insns_num;

  if ((bb_deleted_insns_num = remove_unreachable_bbs (gen_ctx)) != 0) {
    DEBUG (1, { fprintf (debug_file, "%ld deleted unrechable bb insns\n", bb_deleted_insns_num); });
  }
  bitmap_clear (temp_bitmap);
  /* Labels whose address is taken (laddr / lref) can be reached by jmpi and
     must not be removed (issue #424 / MIR #433): */
  for (MIR_lref_data_t lref = curr_func_item->u.func->first_lref; lref != NULL;
       lref = lref->next) {
    bitmap_set_bit_p (temp_bitmap, lref->label->ops[0].u.u);
    if (lref->label2 != NULL)
      bitmap_set_bit_p (temp_bitmap, lref->label2->ops[0].u.u);
  }
  for (bb = DLIST_EL (bb_t, curr_cfg->bbs, 2); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bb_insn_t bb_insn;
    int i, start_nop, bound_nop;

    for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn))
      if (bb_insn->insn->code == MIR_LADDR)
        bitmap_set_bit_p (temp_bitmap, bb_insn->insn->ops[1].u.label->ops[0].u.u);
    if ((bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns)) == NULL) continue;
    if (bb_insn->insn->code == MIR_SWITCH) {
      start_nop = 1;
      bound_nop = bb_insn->insn->nops;
    } else if (MIR_branch_code_p (bb_insn->insn->code)) {
      start_nop = 0;
      bound_nop = 1;
    } else {
      continue;
    }
    for (i = start_nop; i < bound_nop; i++)
      bitmap_set_bit_p (temp_bitmap, bb_insn->insn->ops[i].u.label->ops[0].u.u);
  }
  /* The same holds for labels whose address is stored in lref data, and
     gen_setup_lrefs would read the freed label insns (issue #424): */
  for (MIR_lref_data_t lref = curr_func_item->u.func->first_lref; lref != NULL; lref = lref->next) {
    bitmap_set_bit_p (temp_bitmap, lref->label->ops[0].u.u);
    if (lref->label2 != NULL) bitmap_set_bit_p (temp_bitmap, lref->label2->ops[0].u.u);
  }
  for (bb = DLIST_EL (bb_t, curr_cfg->bbs, 2); bb != NULL; bb = next_bb) {
    edge_t e, out_e;
    bb_insn_t label_bb_insn, last_label_bb_insn, bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns);
    MIR_insn_t insn, next_insn, last_label;

    next_bb = DLIST_NEXT (bb_t, bb);
    if (bb->index != 2 /* BB2 will be used for machinize */
        && (e = DLIST_HEAD (in_edge_t, bb->in_edges)) != NULL && DLIST_NEXT (in_edge_t, e) == NULL
        && (bb_insn == NULL
            || ((insn = bb_insn->insn)->code == MIR_LABEL && DLIST_NEXT (bb_insn_t, bb_insn) == NULL
                && DLIST_PREV (bb_insn_t, bb_insn) == NULL
                && !bitmap_bit_p (temp_bitmap, insn->ops[0].u.u)))) {
      /* empty bb or bb with the only label which can be removed. we can have more one the same
         dest edge (e.g. when removed cond branch to the next insn). */
      out_e = DLIST_HEAD (out_edge_t, bb->out_edges);
      gen_assert (out_e != NULL);
      e->dst = out_e->dst;
      DLIST_REMOVE (in_edge_t, bb->in_edges, e);
      DLIST_INSERT_BEFORE (in_edge_t, out_e->dst->in_edges, out_e, e);
      gen_assert (DLIST_HEAD (in_edge_t, bb->in_edges) == NULL);
      /* Don't shorten phis in dest bbs. We don't care about SSA in this kind of bb. */
      remove_bb (gen_ctx, bb);
      continue;
    }
    if (bb_insn == NULL) continue;
    insn = bb_insn->insn;
    if (!MIR_branch_code_p (insn->code)) continue;
    DEBUG (2, { fprintf (debug_file, "  BB%lu:\n", (unsigned long) bb->index); });
    gen_assert (insn->ops[0].mode == MIR_OP_LABEL);
    if ((next_insn = DLIST_NEXT (MIR_insn_t, insn)) != NULL && next_insn->code == MIR_LABEL
        && next_insn == insn->ops[0].u.label) {
      DEBUG (2, {
        fprintf (debug_file, "  Removing trivial branch insn ");
        MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
      });
      out_e = DLIST_HEAD (out_edge_t, bb->out_edges);
      out_e->fall_through_p = TRUE;
      e = DLIST_NEXT (out_edge_t, out_e);
      gen_assert (e == NULL || DLIST_NEXT (out_edge_t, e) == NULL);
      if (e != NULL) delete_edge (gen_ctx, e);
      gen_delete_insn (gen_ctx, insn);
      next_bb = bb; /* bb can became empty after removing jump.  */
    } else {
      for (;;) {
        for (last_label = insn->ops[0].u.label;
             (next_insn = DLIST_NEXT (MIR_insn_t, last_label)) != NULL
             && next_insn->code == MIR_LABEL;)
          last_label = next_insn;
        if ((next_insn = DLIST_NEXT (MIR_insn_t, last_label)) != NULL
            && next_insn->code == MIR_JMP) {
          last_label = next_insn->ops[0].u.label;
        }
        if (insn->ops[0].u.label == last_label) break;
        DEBUG (2, {
          fprintf (debug_file, "  Changing label in branch insn ");
          MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, FALSE);
        });
        label_bb_insn = insn->ops[0].u.label->data;
        insn->ops[0].u.label = last_label;
        last_label_bb_insn = last_label->data;
        gen_assert (label_bb_insn->bb != last_label_bb_insn->bb);
        e = find_edge (bb, label_bb_insn->bb);
        e->dst = last_label_bb_insn->bb;
        DLIST_REMOVE (in_edge_t, label_bb_insn->bb->in_edges, e);
        /* We don't need to keep the edge order as we are already off SSA: */
        DLIST_APPEND (in_edge_t, e->dst->in_edges, e);
        DEBUG (2, {
          fprintf (debug_file, "  , result insn ");
          MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
        });
        maybe_unreachable_bb_p = TRUE;
      }
    }
  }
  /* Don't shorten phis in dest bbs. We don't care about SSA for new trivial unreachable bbs. */
  if (maybe_unreachable_bb_p) remove_unreachable_bbs (gen_ctx);
  enumerate_bbs (gen_ctx);
}

/* New Page */
/* Aggressive register coalescing */

typedef struct mv {
  bb_insn_t bb_insn;
  size_t freq;
} mv_t;

DEF_VARR (mv_t);

struct coalesce_ctx {
  VARR (mv_t) * moves;
  /* the first and the next res in the coalesced regs group */
  VARR (MIR_reg_t) * first_coalesced_reg, *next_coalesced_reg;
  bitmap_t conflict_matrix;
};

#define moves gen_ctx->coalesce_ctx->moves
#define first_coalesced_reg gen_ctx->coalesce_ctx->first_coalesced_reg
#define next_coalesced_reg gen_ctx->coalesce_ctx->next_coalesced_reg
#define conflict_matrix gen_ctx->coalesce_ctx->conflict_matrix

static void set_scan_var_conflict (gen_ctx_t gen_ctx, int scan_var1, int scan_var2) {
  int temp_scan_var;
  if (scan_var1 > scan_var2) SWAP (scan_var1, scan_var2, temp_scan_var);
  bitmap_set_bit_p (conflict_matrix, scan_var1 * scan_vars_num + scan_var2);
}

static int scan_var_conflict_p (gen_ctx_t gen_ctx, int scan_var1, int scan_var2) {
  int temp_scan_var;
  if (scan_var1 > scan_var2) SWAP (scan_var1, scan_var2, temp_scan_var);
  return bitmap_bit_p (conflict_matrix, scan_var1 * scan_vars_num + scan_var2);
}

static void process_bb_conflicts (gen_ctx_t gen_ctx, bb_t bb, MIR_insn_t start_insn,
                                  MIR_insn_t tail_insn) {
  MIR_reg_t var;
  size_t nel;
  int scan_var, ignore_scan_var, live_scan_var, op_num;
  bitmap_iterator_t bi;
  insn_var_iterator_t insn_var_iter;

  bitmap_clear (live_vars);
  if (bb->live_out != NULL) FOREACH_BITMAP_BIT (bi, bb->live_out, nel) {
      bitmap_set_bit_p (live_vars, nel);
    }
  for (MIR_insn_t insn = tail_insn;; insn = DLIST_PREV (MIR_insn_t, insn)) {
    ignore_scan_var = -1;
    if (move_p (insn)) ignore_scan_var = var_to_scan_var (gen_ctx, insn->ops[1].u.var);
    FOREACH_OUT_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
      if ((scan_var = var_to_scan_var (gen_ctx, var)) < 0) continue;
      FOREACH_BITMAP_BIT (bi, live_vars, nel) {
        live_scan_var = (MIR_reg_t) nel;
        if (live_scan_var != scan_var && live_scan_var != ignore_scan_var)
          set_scan_var_conflict (gen_ctx, scan_var, live_scan_var);
      }
      bitmap_clear_bit_p (live_vars, scan_var);
    }
    FOREACH_IN_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
      if ((scan_var = var_to_scan_var (gen_ctx, var)) >= 0) bitmap_set_bit_p (live_vars, scan_var);
    }
    if (insn == start_insn) break;
  }
  gen_assert (bitmap_equal_p (bb->live_in, live_vars));
}

static void build_conflict_matrix (gen_ctx_t gen_ctx) {
  bitmap_clear (conflict_matrix);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    if (DLIST_HEAD (bb_insn_t, bb->bb_insns) == NULL) continue;
    process_bb_conflicts (gen_ctx, bb, DLIST_HEAD (bb_insn_t, bb->bb_insns)->insn,
                          DLIST_TAIL (bb_insn_t, bb->bb_insns)->insn);
  }
  DEBUG (2, {
    fprintf (debug_file, "  Conflict matrix size=%lu, scan vars = %d\n",
             (unsigned long) bitmap_size (conflict_matrix), scan_vars_num);
  });
}

static int substitute_reg (gen_ctx_t gen_ctx, MIR_reg_t *reg) {
  if (*reg == MIR_NON_VAR || VARR_GET (MIR_reg_t, first_coalesced_reg, *reg) == *reg) return FALSE;
  *reg = VARR_GET (MIR_reg_t, first_coalesced_reg, *reg);
  return TRUE;
}

static int mv_freq_cmp (const void *v1p, const void *v2p) {
  const mv_t *mv1 = (const mv_t *) v1p;
  const mv_t *mv2 = (const mv_t *) v2p;

  if (mv1->freq > mv2->freq) return -1;
  if (mv1->freq < mv2->freq) return 1;
  return (long) mv1->bb_insn->index - (long) mv2->bb_insn->index;
}

static int var_conflict_p (gen_ctx_t gen_ctx, MIR_reg_t var1, MIR_reg_t var2) {
  gen_assert (var1 == VARR_GET (MIR_reg_t, first_coalesced_reg, var1));
  gen_assert (var2 == VARR_GET (MIR_reg_t, first_coalesced_reg, var2));
  for (MIR_reg_t last_reg1 = var1, reg1 = VARR_GET (MIR_reg_t, next_coalesced_reg, var1);;
       reg1 = VARR_GET (MIR_reg_t, next_coalesced_reg, reg1)) {
    int scan_var1 = var_to_scan_var (gen_ctx, reg1);
    for (MIR_reg_t last_reg2 = var2, reg2 = VARR_GET (MIR_reg_t, next_coalesced_reg, var2);;
         reg2 = VARR_GET (MIR_reg_t, next_coalesced_reg, reg2)) {
      int scan_var2 = var_to_scan_var (gen_ctx, reg2);
      if (scan_var_conflict_p (gen_ctx, scan_var1, scan_var2)) return TRUE;
      if (reg2 == last_reg2) break;
    }
    if (reg1 == last_reg1) break;
  }
  return FALSE;
}

#if !MIR_NO_DBINFO
static MIR_reg_t debug_source_reg (gen_ctx_t gen_ctx, MIR_reg_t reg);
#endif

/* Merge two sets of coalesced regs given correspondingly by regs REG1 and REG2.  */
static void merge_regs (gen_ctx_t gen_ctx, MIR_reg_t reg1, MIR_reg_t reg2) {
  MIR_reg_t reg, first, first2, last, next, temp;

  first = VARR_GET (MIR_reg_t, first_coalesced_reg, reg1);
  if ((first2 = VARR_GET (MIR_reg_t, first_coalesced_reg, reg2)) == first) return;
  int hard_p = MIR_reg_hard_reg_name (gen_ctx->ctx, first - MAX_HARD_REG, curr_func_item->u.func) != NULL;
  int hard2_p = MIR_reg_hard_reg_name (gen_ctx->ctx, first2 - MAX_HARD_REG, curr_func_item->u.func) != NULL;
  int swap_p = hard2_p || (!hard_p && first2 < first);
#if !MIR_NO_DBINFO
  /* -g: name the merged set after a source variable, so the variable's
     debugger home keeps tracking it (see setup_debug_stale_regs). */
  if (!hard_p && !hard2_p
      && bitmap_bit_p (debug_var_regs, first) != bitmap_bit_p (debug_var_regs, first2))
    swap_p = bitmap_bit_p (debug_var_regs, first2);
#endif
  if (swap_p) {
    SWAP (first, first2, temp);
    SWAP (reg1, reg2, temp);
  }
  for (last = reg2, reg = VARR_GET (MIR_reg_t, next_coalesced_reg, reg2);;
       reg = VARR_GET (MIR_reg_t, next_coalesced_reg, reg)) {
    VARR_SET (MIR_reg_t, first_coalesced_reg, reg, first);
    if (reg == reg2) break;
    last = reg;
  }
  next = VARR_GET (MIR_reg_t, next_coalesced_reg, first);
  VARR_SET (MIR_reg_t, next_coalesced_reg, first, reg2);
  VARR_SET (MIR_reg_t, next_coalesced_reg, last, next);
}

static void update_bitmap_after_coalescing (gen_ctx_t gen_ctx, bitmap_t bm) {
  MIR_reg_t reg, first_reg;
  size_t nel;
  bitmap_iterator_t bi;

  FOREACH_BITMAP_BIT (bi, bm, nel) {
    reg = (MIR_reg_t) nel;
    if (reg <= MAX_HARD_REG) continue;
    if ((first_reg = VARR_GET (MIR_reg_t, first_coalesced_reg, reg)) == reg) continue;
    bitmap_clear_bit_p (bm, reg);
    bitmap_set_bit_p (bm, first_reg);
  }
}

static void collect_moves (gen_ctx_t gen_ctx) {
  gen_assert (optimize_level > 0);
  VARR_TRUNC (mv_t, moves, 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    for (bb_insn_t bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns); bb_insn != NULL;
         bb_insn = DLIST_NEXT (bb_insn_t, bb_insn)) {
      MIR_insn_t insn = bb_insn->insn;
      mv_t mv;

      if (move_p (insn)) {
        mv.bb_insn = bb_insn;
        mv.freq = 1;
        for (int i = bb_loop_level (bb); i > 0; i--)
          if (mv.freq < SIZE_MAX / 8) mv.freq *= LOOP_COST_FACTOR;
        VARR_PUSH (mv_t, moves, mv);
      }
    }
  }
  qsort (VARR_ADDR (mv_t, moves), VARR_LENGTH (mv_t, moves), sizeof (mv_t), mv_freq_cmp);
}

static void scan_collected_moves (gen_ctx_t gen_ctx) {
  for (size_t i = 0; i < VARR_LENGTH (mv_t, moves); i++) {
    mv_t mv = VARR_GET (mv_t, moves, i);
    MIR_insn_t insn = mv.bb_insn->insn;
    collect_scan_var (gen_ctx, insn->ops[0].u.var);
    collect_scan_var (gen_ctx, insn->ops[1].u.var);
  }
}

static void coalesce (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t reg, sreg, dreg, first_reg, first_sreg, first_dreg, sreg_var, dreg_var;
  MIR_insn_t insn, new_insn, next_insn;
  bb_t bb;
  bb_insn_t bb_insn;
  mv_t mv;
  size_t nops;
  int coalesced_moves = 0, change_p;

  gen_assert (optimize_level > 0);
  VARR_TRUNC (MIR_reg_t, first_coalesced_reg, 0);
  VARR_TRUNC (MIR_reg_t, next_coalesced_reg, 0);
  for (MIR_reg_t i = 0; i <= curr_cfg->max_var; i++) {
    VARR_PUSH (MIR_reg_t, first_coalesced_reg, i);
    VARR_PUSH (MIR_reg_t, next_coalesced_reg, i);
  }
  build_conflict_matrix (gen_ctx);
  /* Coalesced moves, most frequently executed first. */
  for (size_t i = 0; i < VARR_LENGTH (mv_t, moves); i++) {
    mv = VARR_GET (mv_t, moves, i);
    bb_insn = mv.bb_insn;
    insn = bb_insn->insn;
    dreg = insn->ops[0].u.var;
    sreg = insn->ops[1].u.var;
    gen_assert (sreg > MAX_HARD_REG && dreg > MAX_HARD_REG);
    first_sreg = VARR_GET (MIR_reg_t, first_coalesced_reg, sreg);
    first_dreg = VARR_GET (MIR_reg_t, first_coalesced_reg, dreg);
    if (first_sreg == first_dreg) {
      coalesced_moves++;
      DEBUG (2, {
        fprintf (debug_file, "Coalescing move r%d-r%d (freq=%llud):", sreg, dreg,
                 (unsigned long long) mv.freq);
        print_bb_insn (gen_ctx, bb_insn, TRUE);
      });
    } else {
      sreg_var = first_sreg;
      dreg_var = first_dreg;
      if (!var_conflict_p (gen_ctx, sreg_var, dreg_var)
          && (MIR_reg_hard_reg_name (ctx, first_sreg - MAX_HARD_REG, curr_func_item->u.func) == NULL
              || MIR_reg_hard_reg_name (ctx, first_dreg - MAX_HARD_REG, curr_func_item->u.func)
                   == NULL)) {
        coalesced_moves++;
        DEBUG (2, {
          fprintf (debug_file, "Coalescing move r%d-r%d (freq=%llu):", sreg, dreg,
                   (unsigned long long) mv.freq);
          print_bb_insn (gen_ctx, bb_insn, TRUE);
        });
        merge_regs (gen_ctx, sreg, dreg);
      }
    }
  }
  reg_info_t *reg_infos = VARR_ADDR (reg_info_t, curr_cfg->reg_info);
  for (reg = MAX_HARD_REG + 1; reg <= curr_cfg->max_var; reg++) {
    if ((first_reg = VARR_GET (MIR_reg_t, first_coalesced_reg, reg)) == reg) continue;
    reg_infos[first_reg].freq += reg_infos[reg].freq;
    reg_infos[reg].freq = 0;
#if !MIR_NO_DBINFO
    /* A source variable, or one of its SSA versions, merged into a set named
       after another reg: the variable's own home misses those writes. */
    MIR_reg_t src = debug_source_reg (gen_ctx, reg);
    if (src != MIR_NON_VAR && src != first_reg) bitmap_set_bit_p (debug_stale_regs, src);
#endif
  }
  for (size_t i = 0; i < VARR_LENGTH (mv_t, moves); i++) {
    mv = VARR_GET (mv_t, moves, i);
    bb_insn = mv.bb_insn;
    bb = bb_insn->bb;
    insn = bb_insn->insn;
    dreg = insn->ops[0].u.var;
    sreg = insn->ops[1].u.var;
    gen_assert (sreg > MAX_HARD_REG && dreg > MAX_HARD_REG);
    first_reg = VARR_GET (MIR_reg_t, first_coalesced_reg, sreg);
    if (first_reg != VARR_GET (MIR_reg_t, first_coalesced_reg, dreg)) continue;
    if (DLIST_TAIL (bb_insn_t, bb->bb_insns) == bb_insn
        && DLIST_HEAD (bb_insn_t, bb->bb_insns) == bb_insn) { /* bb is becoming empty */
      new_insn = MIR_new_label (ctx);
      MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
      add_new_bb_insn (gen_ctx, new_insn, bb, FALSE);
      DEBUG (2, {
        fprintf (debug_file, "Adding label for becoming empty BB ");
        MIR_output_insn (ctx, debug_file, new_insn, curr_func_item->u.func, TRUE);
      });
    }
    DEBUG (2, {
      fprintf (debug_file, "Deleting coalesced move ");
      MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
    });
    gen_delete_insn (gen_ctx, insn);
  }
  for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
       insn = next_insn) {
    next_insn = DLIST_NEXT (MIR_insn_t, insn);
    nops = MIR_insn_nops (ctx, insn);
    change_p = FALSE;
    for (size_t i = 0; i < nops; i++) {
      MIR_op_t *op = &insn->ops[i];
      switch (op->mode) {
      case MIR_OP_VAR: change_p = substitute_reg (gen_ctx, &op->u.var) || change_p; break;
      case MIR_OP_VAR_MEM:
        change_p = substitute_reg (gen_ctx, &op->u.var_mem.base) || change_p;
        change_p = substitute_reg (gen_ctx, &op->u.var_mem.index) || change_p;
        break;
      default: /* do nothing */ break;
      }
    }
    if (change_p)
      for (dead_var_t dv = DLIST_HEAD (dead_var_t, ((bb_insn_t) insn->data)->insn_dead_vars);
           dv != NULL; dv = DLIST_NEXT (dead_var_t, dv)) {
        if (dv->var <= MAX_HARD_REG) continue;
        reg = dv->var;
        if ((first_reg = VARR_GET (MIR_reg_t, first_coalesced_reg, reg)) != reg)
          dv->var = first_reg;
      }
  }
  /* Update live_in & live_out */
  for (bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    update_bitmap_after_coalescing (gen_ctx, bb->live_in);
    update_bitmap_after_coalescing (gen_ctx, bb->live_out);
  }
  DEBUG (1, {
    int moves_num = (int) VARR_LENGTH (mv_t, moves);
    if (coalesced_moves != 0) {
      fprintf (debug_file, "Coalesced Moves = %d out of %d moves (%.1f%%)\n", coalesced_moves,
               moves_num, 100.0 * coalesced_moves / moves_num);
    }
  });
}
#undef live_in
#undef live_out

static void init_coalesce (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  gen_ctx->coalesce_ctx = gen_malloc (gen_ctx, sizeof (struct coalesce_ctx));
  VARR_CREATE (mv_t, moves, alloc, 0);
  VARR_CREATE (MIR_reg_t, first_coalesced_reg, alloc, 0);
  VARR_CREATE (MIR_reg_t, next_coalesced_reg, alloc, 0);
  conflict_matrix = bitmap_create (alloc);
}

static void finish_coalesce (gen_ctx_t gen_ctx) {
  VARR_DESTROY (mv_t, moves);
  VARR_DESTROY (MIR_reg_t, first_coalesced_reg);
  VARR_DESTROY (MIR_reg_t, next_coalesced_reg);
  bitmap_destroy (conflict_matrix);
  gen_free (gen_ctx, gen_ctx->coalesce_ctx);
  gen_ctx->coalesce_ctx = NULL;
}

/* New page */

static void add_reload (gen_ctx_t gen_ctx, MIR_insn_t anchor, const MIR_op_t *op1,
                        const MIR_op_t *op2, MIR_type_t type, int to_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t new_insn;
  MIR_insn_code_t move_code = get_move_code (type);
  if (to_p) {
    new_insn = MIR_new_insn (ctx, move_code, *op1, *op2);
    gen_add_insn_after (gen_ctx, anchor, new_insn);
  } else {
    new_insn = MIR_new_insn (ctx, move_code, *op2, *op1);
    gen_add_insn_before (gen_ctx, anchor, new_insn);
  }
  DEBUG (2, {
    fprintf (debug_file, "    Add %s insn", (to_p ? "after" : "before"));
    MIR_output_insn (ctx, debug_file, anchor, curr_func_item->u.func, FALSE);
    fprintf (debug_file, ": ");
    MIR_output_insn (ctx, debug_file, new_insn, curr_func_item->u.func, TRUE);
  });
}

static void add_inout_reloads (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_context_t ctx = gen_ctx->ctx;
  int out_p;
  MIR_op_mode_t mode;
  MIR_type_t type;
  MIR_reg_t temp_reg;
  MIR_op_t temp_op;

  gen_assert (MIR_insn_nops (ctx, insn) >= 2 && !MIR_call_code_p (insn->code)
              && insn->code != MIR_RET);
  MIR_insn_op_mode (ctx, insn, 1, &out_p);
  gen_assert (!out_p);
  mode = MIR_insn_op_mode (ctx, insn, 0, &out_p);
  gen_assert (out_p && mode == MIR_insn_op_mode (ctx, insn, 1, &out_p) && !out_p);
  type = mode2type (mode);
  temp_reg = gen_new_temp_reg (gen_ctx, type, curr_func_item->u.func);
  temp_op = _MIR_new_var_op (ctx, temp_reg);
  add_reload (gen_ctx, insn, &insn->ops[1], &temp_op, type, FALSE);
  add_reload (gen_ctx, insn, &insn->ops[0], &temp_op, type, TRUE);
  insn->ops[0] = insn->ops[1] = temp_op;
}

static void make_io_dup_op_insns (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func;
  MIR_insn_t insn, next_insn;
  MIR_insn_code_t code;
  MIR_op_t mem_op, *mem_op_ref;
  MIR_op_mode_t mode;
  MIR_type_t type;
  MIR_reg_t temp_reg, type_regs[MIR_T_BOUND];
  size_t i;
  int out_p;

  gen_assert (curr_func_item->item_type == MIR_func_item);
  func = curr_func_item->u.func;
  for (i = 0; target_io_dup_op_insn_codes[i] != MIR_INSN_BOUND; i++)
    bitmap_set_bit_p (insn_to_consider, target_io_dup_op_insn_codes[i]);
  for (type = 0; type < MIR_T_BOUND; type++) type_regs[type] = MIR_NON_VAR;
  for (insn = DLIST_HEAD (MIR_insn_t, func->insns); insn != NULL; insn = next_insn) {
    next_insn = DLIST_NEXT (MIR_insn_t, insn);
    code = insn->code;
    if (code == MIR_LABEL || MIR_addr_code_p (code) || code == MIR_USE) continue;
    if (bitmap_bit_p (insn_to_consider, code) && !MIR_op_eq_p (ctx, insn->ops[0], insn->ops[1]))
      add_inout_reloads (gen_ctx, insn);
    if (target_insn_ok_p (gen_ctx, insn)) continue;
    for (i = 0; i < insn->nops; i++) { /* try to change one non-dup mem op to reg */
      if (insn->ops[i].mode != MIR_OP_VAR_MEM) continue;
      if (bitmap_bit_p (insn_to_consider, code) && (i == 0 || i == 1)) continue;
      mode = MIR_insn_op_mode (ctx, insn, i, &out_p);
      type = mode2type (mode);
      /* we don't use hard regs for this type: */
      if (get_temp_hard_reg (type, TRUE) == MIR_NON_VAR) continue;
      if (type_regs[type] == MIR_NON_VAR)
        type_regs[type] = gen_new_temp_reg (gen_ctx, type, curr_func_item->u.func);
      mem_op = insn->ops[i];
      insn->ops[i] = _MIR_new_var_op (ctx, type_regs[type]);
      if (target_insn_ok_p (gen_ctx, insn)) {
        add_reload (gen_ctx, insn, &mem_op, &insn->ops[i], type, out_p);
        type_regs[type] = MIR_NON_VAR;
        break;
      }
      insn->ops[i] = mem_op;
    }
    if (i < insn->nops) continue;
    if (bitmap_bit_p (insn_to_consider, code) && insn->ops[0].mode == MIR_OP_VAR_MEM) {
      add_inout_reloads (gen_ctx, insn);
      if (target_insn_ok_p (gen_ctx, insn)) continue;
    }
    for (i = 0; i < insn->nops; i++) { /* change all non-dup mem ops to pseudo */
      if (insn->ops[i].mode != MIR_OP_VAR_MEM) continue;
      if (bitmap_bit_p (insn_to_consider, code) && (i == 0 || i == 1)) continue;
      mode = MIR_insn_op_mode (ctx, insn, i, &out_p);
      type = mode2type (mode);
      /* we don't use hard regs for this type: */
      if (get_temp_hard_reg (type, TRUE) == MIR_NON_VAR) continue;
      temp_reg = gen_new_temp_reg (gen_ctx, type, curr_func_item->u.func);
      mem_op_ref = &insn->ops[i];
      insn->ops[i] = _MIR_new_var_op (ctx, temp_reg);
      add_reload (gen_ctx, insn, mem_op_ref, &insn->ops[i], type, out_p);
    }
    /* target_insn_ok_p still can return FALSE here for insn which will be converted to builtin */
  }
}

/* New Page */

/* Register allocation */

typedef struct allocno_info {
  MIR_reg_t reg;
  int tied_reg_p;
  reg_info_t *reg_infos;
} allocno_info_t;

DEF_VARR (allocno_info_t);

typedef struct spill_cache_el {
  uint32_t age;
  MIR_reg_t slot;
} spill_cache_el_t;

DEF_VARR (spill_cache_el_t);

DEF_VARR (bitmap_t);

typedef struct lr_gap {
  int16_t hreg;    /* key, hard reg assigned to reg */
  int16_t type;    /* type of reg */
  int spill_cost;  /* cached gap_lr_spill_cost(lr) */
  MIR_reg_t reg;   /* reg of the gap lr */
  live_range_t lr; /* the gap lr, lr->start is another key */
} lr_gap_t;

DEF_VARR (lr_gap_t);
DEF_HTAB (lr_gap_t);

typedef struct spill_el {
  MIR_reg_t reg;
  signed char spill_p, edge_p, bb_end_p /* used only for !edge_p */;
  union {
    edge_t e;
    bb_t bb;
  } u;
} spill_el_t;

DEF_VARR (spill_el_t);

typedef struct insn_reload {
  MIR_type_t type;
  MIR_reg_t var, hreg;
} insn_reload_t;

#define MAX_INSN_RELOADS (2 * 4) /* 2 temp regs * 4 types */
struct ra_ctx {
  MIR_reg_t start_mem_loc;
  VARR (MIR_reg_t) * reg_renumber;
  VARR (allocno_info_t) * sorted_regs;
  VARR (bitmap_t) * used_locs, *busy_used_locs; /* indexed by bb or point */
  VARR (bitmap_t) * var_bbs;
  VARR (lr_gap_t) * spill_gaps, *curr_gaps; /* used to find live ranges to spill */
  /* Per-live-range unions of used/busy locs over the range's points, rebuilt at
     each get_hard_reg_with_split call and reused across all hard regs. */
  VARR (bitmap_t) * lr_all_unions, *lr_busy_unions;
  bitmap_t lr_gap_bitmaps[MAX_HARD_REG + 1];
  HTAB (lr_gap_t) * lr_gap_tab;
  VARR (spill_el_t) * spill_els;
  VARR (spill_cache_el_t) * spill_cache;
  uint32_t spill_cache_age;
  bitmap_t conflict_locs1;
  /* Constant rematerialization: pseudo regs whose single def is `mov r, int`.
     A spilled const reg needs no stack traffic: the def store is dropped and
     each use either folds the immediate into the insn or reloads it with a
     mov.  Bitmaps are sized to max_var+1 per function; vals holds the
     constant. */
  bitmap_t remat_const_regs, remat_killed;
  VARR (uint64_t) * remat_vals;
  reg_info_t *curr_reg_infos;
  int in_reloads_num, out_reloads_num;
  insn_reload_t in_reloads[MAX_INSN_RELOADS], out_reloads[MAX_INSN_RELOADS];
};

#define start_mem_loc gen_ctx->ra_ctx->start_mem_loc
#define reg_renumber gen_ctx->ra_ctx->reg_renumber
#define sorted_regs gen_ctx->ra_ctx->sorted_regs
#define used_locs gen_ctx->ra_ctx->used_locs
#define busy_used_locs gen_ctx->ra_ctx->busy_used_locs
#define var_bbs gen_ctx->ra_ctx->var_bbs
#define spill_gaps gen_ctx->ra_ctx->spill_gaps
#define curr_gaps gen_ctx->ra_ctx->curr_gaps
#define lr_all_unions gen_ctx->ra_ctx->lr_all_unions
#define lr_busy_unions gen_ctx->ra_ctx->lr_busy_unions
#define lr_gap_bitmaps gen_ctx->ra_ctx->lr_gap_bitmaps
#define lr_gap_tab gen_ctx->ra_ctx->lr_gap_tab
#define spill_els gen_ctx->ra_ctx->spill_els
#define spill_cache gen_ctx->ra_ctx->spill_cache
#define spill_cache_age gen_ctx->ra_ctx->spill_cache_age
#define conflict_locs1 gen_ctx->ra_ctx->conflict_locs1
#define remat_const_regs gen_ctx->ra_ctx->remat_const_regs
#define remat_killed gen_ctx->ra_ctx->remat_killed
#define remat_vals gen_ctx->ra_ctx->remat_vals
#define curr_reg_infos gen_ctx->ra_ctx->curr_reg_infos
#define in_reloads_num gen_ctx->ra_ctx->in_reloads_num
#define out_reloads_num gen_ctx->ra_ctx->out_reloads_num
#define in_reloads gen_ctx->ra_ctx->in_reloads
#define out_reloads gen_ctx->ra_ctx->out_reloads

/* Priority RA */

#define live_in in
#define live_out out
#define spill_gen gen   /* pseudo regs fully spilled in BB, for them spill_kill is false */
#define spill_kill kill /* pseudo regs referenced in the BB and should use assigned hreg */

static htab_hash_t lr_gap_hash (lr_gap_t el, void *arg MIR_UNUSED) {
  return (htab_hash_t) mir_hash_finish (
    mir_hash_step (mir_hash_step (mir_hash_init (0x88), (uint64_t) el.hreg),
                   (uint64_t) el.lr->start));
}

static int lr_gap_eq (lr_gap_t el1, lr_gap_t el2, void *arg MIR_UNUSED) {
  return el1.hreg == el2.hreg && el1.lr->start == el2.lr->start;
}

static int gap_lr_spill_cost (gen_ctx_t gen_ctx, live_range_t lr);

static void insert_lr_gap (gen_ctx_t gen_ctx, int hreg, MIR_type_t type, MIR_reg_t reg,
                           live_range_t lr) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  lr_gap_t el = {hreg, type, gap_lr_spill_cost (gen_ctx, lr), reg, lr}, tab_el;
  gen_assert (lr->lr_bb != NULL);
  if (lr_gap_bitmaps[hreg] == NULL)
    lr_gap_bitmaps[hreg] = bitmap_create2 (alloc, 3 * lr->start / 2);
  bitmap_set_bit_p (lr_gap_bitmaps[hreg], lr->start);
  HTAB_DO (lr_gap_t, lr_gap_tab, el, HTAB_INSERT, tab_el);
}

static void delete_lr_gap (gen_ctx_t gen_ctx, int hreg, live_range_t lr) {
  lr_gap_t el, tab_el;
  gen_assert (lr->lr_bb != NULL && lr_gap_bitmaps[hreg] != NULL);
  bitmap_clear_bit_p (lr_gap_bitmaps[hreg], lr->start);
  el.hreg = hreg;
  el.lr = lr;
  HTAB_DO (lr_gap_t, lr_gap_tab, el, HTAB_DELETE, tab_el);
}

static inline int find_lr_gap (gen_ctx_t gen_ctx, int hreg, int point, lr_gap_t *tab_el) {
  struct live_range lr;
  lr_gap_t el;
  if (lr_gap_bitmaps[hreg] == NULL || !bitmap_bit_p (lr_gap_bitmaps[hreg], point)) return FALSE;
  el.hreg = hreg;
  lr.start = point;
  el.lr = &lr;
  return HTAB_DO (lr_gap_t, lr_gap_tab, el, HTAB_FIND, *tab_el);
}

static void init_lr_gap_tab (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  for (int i = 0; i <= MAX_HARD_REG; i++) lr_gap_bitmaps[i] = NULL;
  HTAB_CREATE (lr_gap_t, lr_gap_tab, alloc, 1024, lr_gap_hash, lr_gap_eq, NULL);
}

static void finish_lr_gap_tab (gen_ctx_t gen_ctx) {
  for (int i = 0; i <= MAX_HARD_REG; i++)
    if (lr_gap_bitmaps[i] != NULL) bitmap_destroy (lr_gap_bitmaps[i]);
  HTAB_DESTROY (lr_gap_t, lr_gap_tab);
}

static int allocno_info_compare_func (const void *a1, const void *a2) {
  const allocno_info_t *allocno_info1 = (const allocno_info_t *) a1,
                       *allocno_info2 = (const allocno_info_t *) a2;
  MIR_reg_t reg1 = allocno_info1->reg, reg2 = allocno_info2->reg;
  reg_info_t *reg_infos = allocno_info1->reg_infos;
  long diff;

  gen_assert (reg_infos == allocno_info2->reg_infos);
  if (allocno_info1->tied_reg_p) {
    if (allocno_info2->tied_reg_p) return -1;
  } else if (allocno_info2->tied_reg_p) {
    return 1;
  }
  if ((diff = reg_infos[reg2].freq - reg_infos[reg1].freq) != 0) return diff;
  if (reg_infos[reg2].live_length < reg_infos[reg1].live_length) return -1;
  if (reg_infos[reg1].live_length < reg_infos[reg2].live_length) return 1;
  return reg1 < reg2 ? -1 : 1; /* make sort stable */
}

static int hreg_in_bitmap_p (int hreg, MIR_type_t type, int nregs, bitmap_t bm) {
  for (int i = 0; i < nregs; i++)
    if (bitmap_bit_p (bm, target_nth_loc (hreg, type, i))) return TRUE;
  return FALSE;
}

static MIR_reg_t get_hard_reg (gen_ctx_t gen_ctx, MIR_reg_t type, bitmap_t conflict_locs) {
  MIR_reg_t hreg, curr_hreg, best_hreg = MIR_NON_VAR;
  int n, k, nregs, best_saved_p = FALSE;
  for (n = 0; n <= MAX_HARD_REG; n++) {
#ifdef TARGET_HARD_REG_ALLOC_ORDER
    hreg = TARGET_HARD_REG_ALLOC_ORDER (n);
#else
    hreg = n;
#endif
    if (bitmap_bit_p (conflict_locs, hreg)) continue;
    if (!target_hard_reg_type_ok_p (hreg, type) || target_fixed_hard_reg_p (hreg)) continue;
    if ((nregs = target_locs_num (hreg, type)) > 1) {
      /* This is a property of *this* hreg.  When candidates are visited in
         increasing order every later hreg fails the same test, so `break` is a
         valid (and much cheaper) early exit.  With TARGET_HARD_REG_ALLOC_ORDER
         the order is arbitrary, and there `break` would silently discard
         still-usable registers -- skip just this one instead. */
#ifdef TARGET_HARD_REG_ALLOC_ORDER
      if (target_nth_loc (hreg, type, nregs - 1) > MAX_HARD_REG) continue;
#else
      if (target_nth_loc (hreg, type, nregs - 1) > MAX_HARD_REG) break;
#endif
      for (k = nregs - 1; k > 0; k--) {
        curr_hreg = target_nth_loc (hreg, type, k);
        if (target_fixed_hard_reg_p (curr_hreg) || bitmap_bit_p (conflict_locs, curr_hreg)) break;
      }
      if (k > 0) continue;
    }
    if (best_hreg == MIR_NON_VAR
        || (best_saved_p && bitmap_bit_p (call_used_hard_regs[MIR_T_UNDEF], hreg))) {
      best_hreg = hreg;
      best_saved_p = !bitmap_bit_p (call_used_hard_regs[MIR_T_UNDEF], hreg);
    }
  }
  return best_hreg;
}

/* Return cost spill of given lr */
static int gap_lr_spill_cost (gen_ctx_t gen_ctx, live_range_t lr) {
  int cost_factor = LOOP_COST_FACTOR / 2;
  bitmap_clear (temp_bitmap);
  for (lr_bb_t lr_bb = lr->lr_bb; lr_bb != NULL; lr_bb = lr_bb->next)
    bitmap_set_bit_p (temp_bitmap, lr_bb->bb->index);
  int cost = 0;
  for (lr_bb_t lr_bb = lr->lr_bb; lr_bb != NULL; lr_bb = lr_bb->next) {
    bb_t bb = lr_bb->bb;
    int level, max_level, bb_level = bb_loop_level (bb) + 1;
    edge_t e;
    max_level = -1;
    for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e))
      if (!bitmap_bit_p (temp_bitmap, e->dst->index)
          && (level = bb_loop_level (e->dst) + 1) > max_level)
        max_level = level;
    if (max_level >= 0) cost += (max_level < bb_level ? max_level : bb_level) * cost_factor;
    max_level = -1;
    for (e = DLIST_HEAD (in_edge_t, bb->in_edges); e != NULL; e = DLIST_NEXT (in_edge_t, e))
      if (!bitmap_bit_p (temp_bitmap, e->src->index)
          && (level = bb_loop_level (e->src) + 1) > max_level)
        max_level = level;
    if (max_level >= 0) cost += (max_level < bb_level ? max_level : bb_level) * cost_factor;
  }
  return cost;
}

static void find_lr_gaps (gen_ctx_t gen_ctx, live_range_t for_lr, MIR_reg_t hreg, MIR_type_t type,
                          int nregs MIR_UNUSED, int *spill_cost, VARR (lr_gap_t) * lr_gaps) {
  MIR_reg_t curr_hreg;
  int i, j, cont, slots_num = target_locs_num (hreg, type);
  int found_p MIR_UNUSED;
  lr_gap_t lr_gap, last_lr_gap;
  /* Accumulate over all slots of the hard reg.  This used to be reset inside the
     loop below, so for a type occupying more than one hard-reg slot only the
     last slot's cost reached the caller and `profit -= cost` under-charged the
     spill, skewing the allocation choice. */
  *spill_cost = 0;
  for (i = 0; i < slots_num; i++) {
    curr_hreg = target_nth_loc (hreg, type, i);
    gen_assert (curr_hreg <= MAX_HARD_REG);
    if (VARR_LENGTH (lr_gap_t, lr_gaps) == 0) {
      last_lr_gap.lr = NULL;
    } else {
      last_lr_gap = VARR_LAST (lr_gap_t, lr_gaps);
    }
    /* Find the nearest gap start at or below for_lr->start.  find_lr_gap first
       tests lr_gap_bitmaps[hreg], so the old bit-at-a-time backward walk cost
       O(program points) per live range per slot -- quadratic on huge functions
       (SQLite's sqlite3VdbeExec is ~49K insns).  Ask the bitmap directly for the
       previous set bit instead; the htab lookup then confirms it. */
    j = -1;
    if (lr_gap_bitmaps[curr_hreg] != NULL && for_lr->start >= 0) {
      size_t prev;
      int probe = for_lr->start;
      /* A set bit does not guarantee an htab entry, so keep stepping down to
         the next set bit on a miss -- same result as the old linear scan. */
      while (probe >= 0
             && bitmap_prev_set_bit_p (lr_gap_bitmaps[curr_hreg], (size_t) probe, &prev)) {
        if (find_lr_gap (gen_ctx, curr_hreg, (int) prev, &lr_gap)) {
          j = (int) prev;
          break;
        }
        probe = (int) prev - 1;
      }
    }
    cont = for_lr->start + 1;
    if (j >= 0 && lr_gap.lr->finish >= for_lr->start) { /* found the leftmost interesecting */
      cont = lr_gap.lr->finish + 1;
      if (last_lr_gap.lr != lr_gap.lr) {
        VARR_PUSH (lr_gap_t, lr_gaps, lr_gap);
        *spill_cost += lr_gap.spill_cost;
        last_lr_gap = lr_gap;
      }
    }
    /* Scan forward for gap starts.  find_lr_gap tests lr_gap_bitmaps[curr_hreg]
       first, so stepping one program point at a time made this O(range length)
       per slot -- the dominant cost of register allocation on large functions.
       Jump straight to the next set bit instead; behaviour is identical because
       a clear bit can never produce a gap. */
    for (j = cont; j <= for_lr->finish; j++) {
      size_t nxt;
      if (lr_gap_bitmaps[curr_hreg] == NULL) break;
      if (!bitmap_next_set_bit_p (lr_gap_bitmaps[curr_hreg], (size_t) j, &nxt)) break;
      if ((int) nxt > for_lr->finish) break;
      j = (int) nxt;
      if (!find_lr_gap (gen_ctx, curr_hreg, j, &lr_gap)) continue;
      if (last_lr_gap.lr != lr_gap.lr) {
        VARR_PUSH (lr_gap_t, lr_gaps, lr_gap);
        *spill_cost += lr_gap.spill_cost;
        last_lr_gap = lr_gap;
      }
      j = lr_gap.lr->finish;
    }
  }
}

#define HREG_MASK_WORDS ((MAX_HARD_REG / 64) + 1)
typedef struct {
  uint64_t w[HREG_MASK_WORDS];
} hreg_mask_t;

static inline void hreg_mask_clear (hreg_mask_t *m) {
  for (int i = 0; i < HREG_MASK_WORDS; i++) m->w[i] = 0;
}
static inline void hreg_mask_set (hreg_mask_t *m, unsigned h) {
  m->w[h / 64] |= (uint64_t) 1 << (h % 64);
}
static inline void hreg_mask_clr (hreg_mask_t *m, unsigned h) {
  m->w[h / 64] &= ~((uint64_t) 1 << (h % 64));
}
static inline int hreg_mask_bit_p (const hreg_mask_t *m, unsigned h) {
  return (int) ((m->w[h / 64] >> (h % 64)) & 1);
}
static inline void hreg_mask_ior_into (hreg_mask_t *d, const hreg_mask_t *s) {
  for (int i = 0; i < HREG_MASK_WORDS; i++) d->w[i] |= s->w[i];
}
static inline hreg_mask_t hreg_mask_from_loc (MIR_type_t type, MIR_reg_t hard_reg) {
  hreg_mask_t m;
  int slots = target_locs_num (hard_reg, type);
  hreg_mask_clear (&m);
  for (int k = 0; k < slots; k++) {
    MIR_reg_t hr = target_nth_loc (hard_reg, type, k);
    if (hr <= MAX_HARD_REG) hreg_mask_set (&m, hr);
  }
  return m;
}

static int hreg_in_mask_p (int hreg, MIR_type_t type, int nregs, const hreg_mask_t *m) {
  for (int i = 0; i < nregs; i++)
    if (hreg_mask_bit_p (m, (unsigned) target_nth_loc (hreg, type, i))) return TRUE;
  return FALSE;
}

/* If we find a hard reg then info about spilled lrs will in spill_gaps */
static MIR_reg_t get_hard_reg_with_split (gen_ctx_t gen_ctx, MIR_reg_t reg, MIR_reg_t type,
                                          live_range_t start_lr, const hreg_mask_t *hreg_used_at,
                                          const hreg_mask_t *hreg_busy_at) {
  MIR_reg_t hreg, curr_hreg, best_hreg = MIR_NON_VAR;
  int n, k, nregs, profit, cost, best_profit = 0, gap_size, best_gap_size = 0;
  int clobbered_p, best_saved_p = FALSE;
  live_range_t lr;
  VARR (lr_gap_t) * temp_gaps;
  hreg_mask_t stack_all[64], stack_busy[64];
  hreg_mask_t *all_un = stack_all, *busy_un = stack_busy;
  size_t nranges = 0, ri;

  for (lr = start_lr; lr != NULL; lr = lr->next) nranges++;
  if (nranges > 64) {
    all_un = gen_malloc (gen_ctx, nranges * sizeof (hreg_mask_t));
    busy_un = gen_malloc (gen_ctx, nranges * sizeof (hreg_mask_t));
  }
  hreg_mask_t non_gap_busy;
  hreg_mask_clear (&non_gap_busy);
  for (ri = 0, lr = start_lr; lr != NULL; lr = lr->next, ri++) {
    hreg_mask_t au, bu;
    hreg_mask_clear (&au);
    hreg_mask_clear (&bu);
    for (int j = lr->start; j <= lr->finish; j++) {
      hreg_mask_ior_into (&au, &hreg_used_at[j]);
      hreg_mask_ior_into (&bu, &hreg_busy_at[j]);
    }
    all_un[ri] = au;
    busy_un[ri] = bu;
    if (lr->lr_bb == NULL) hreg_mask_ior_into (&non_gap_busy, &bu);
  }
  for (n = 0; n <= MAX_HARD_REG; n++) {
#ifdef TARGET_HARD_REG_ALLOC_ORDER
    hreg = TARGET_HARD_REG_ALLOC_ORDER (n);
#else
    hreg = n;
#endif
    if (!target_hard_reg_type_ok_p (hreg, type) || target_fixed_hard_reg_p (hreg)) continue;
    if ((nregs = target_locs_num (hreg, type)) > 1) {
      if (target_nth_loc (hreg, type, nregs - 1) > MAX_HARD_REG) break;
      for (k = nregs - 1; k > 0; k--) {
        curr_hreg = target_nth_loc (hreg, type, k);
        if (target_fixed_hard_reg_p (curr_hreg)) break;
      }
      if (k > 0) continue;
    }
    /* Fast reject: if any non-gap live range of reg conflicts with busy hreg,
       splitting cannot succeed for this hreg. */
    if (hreg_in_mask_p (hreg, type, nregs, &non_gap_busy)) continue;
    VARR_TRUNC (lr_gap_t, curr_gaps, 0);
    profit = curr_reg_infos[reg].freq;
    gap_size = 0;
    for (ri = 0, lr = start_lr; lr != NULL; lr = lr->next, ri++) {
      if (!hreg_in_mask_p (hreg, type, nregs, &all_un[ri])) {
      } else if (!hreg_in_mask_p (hreg, type, nregs, &busy_un[ri])) {
        /* spill other pseudo regs in their gap */
        find_lr_gaps (gen_ctx, lr, hreg, type, nregs, &cost, curr_gaps);
        profit -= cost;
        gap_size += (lr->finish - lr->start + 1);
      } else if (lr->lr_bb == NULL) { /* not a gap */
        break;
      } else { /* spill this pseudo reg gap */
        cost = gap_lr_spill_cost (gen_ctx, lr);
        lr_gap_t lr_gap = {hreg, type, cost, reg, lr};
        profit -= cost;
        VARR_PUSH (lr_gap_t, curr_gaps, lr_gap);
      }
      if (profit < 0 || (best_hreg != MIR_NON_VAR && profit < best_profit)) break;
    }
    if (lr != NULL || profit < 0) continue;
    clobbered_p = bitmap_bit_p (call_used_hard_regs[MIR_T_UNDEF], hreg);
    if (best_hreg == MIR_NON_VAR || profit > best_profit
        || (profit == best_profit && best_saved_p && clobbered_p)
        || (profit == best_profit && best_saved_p == !clobbered_p && gap_size > best_gap_size)) {
      best_hreg = hreg;
      best_profit = profit;
      best_saved_p = !clobbered_p;
      best_gap_size = gap_size;
      SWAP (spill_gaps, curr_gaps, temp_gaps);
    }
  }
  if (nranges > 64) {
    gen_free (gen_ctx, all_un);
    gen_free (gen_ctx, busy_un);
  }
  return best_hreg;
}

static MIR_reg_t get_new_stack_slot (gen_ctx_t gen_ctx, MIR_reg_t type, int *slots_num_ref) {
  MIR_reg_t best_loc;
  int k, slots_num = 1;

  for (k = 0; k < slots_num; k++) {
    if (k == 0) {
      best_loc = (MIR_reg_t) func_stack_slots_num + MAX_HARD_REG + 1;
      slots_num = target_locs_num (best_loc, type);
    }
    func_stack_slots_num++;
    if (k == 0 && (best_loc - MAX_HARD_REG - 1) % slots_num != 0) k--; /* align */
  }
  *slots_num_ref = slots_num;
  return best_loc;
}

static MIR_reg_t get_stack_loc (gen_ctx_t gen_ctx, MIR_reg_t start_loc, MIR_type_t type,
                                bitmap_t conflict_locs, int *slots_num_ref) {
  MIR_reg_t loc, curr_loc, best_loc = MIR_NON_VAR;
  int k, slots_num = 1;
  for (loc = start_loc; loc <= func_stack_slots_num + MAX_HARD_REG; loc++) {
    slots_num = target_locs_num (loc, type);
    if (target_nth_loc (loc, type, slots_num - 1) > func_stack_slots_num + MAX_HARD_REG) break;
    for (k = 0; k < slots_num; k++) {
      curr_loc = target_nth_loc (loc, type, k);
      if (bitmap_bit_p (conflict_locs, curr_loc)) break;
    }
    if (k < slots_num) continue;
    if ((loc - MAX_HARD_REG - 1) % slots_num != 0)
      continue; /* we align stack slots according to the type size */
    best_loc = loc;
    break;
  }
  if (best_loc == MIR_NON_VAR) best_loc = get_new_stack_slot (gen_ctx, type, &slots_num);
  *slots_num_ref = slots_num;
  return best_loc;
}

#define ONLY_SIMPLIFIED_RA FALSE

static MIR_reg_t get_hard_reg_from_mask (gen_ctx_t gen_ctx, MIR_type_t type,
                                         const hreg_mask_t *conflict) {
  MIR_reg_t hreg, curr_hreg, best_hreg = MIR_NON_VAR;
  int n, k, nregs, best_saved_p = FALSE;
  for (n = 0; n <= MAX_HARD_REG; n++) {
#ifdef TARGET_HARD_REG_ALLOC_ORDER
    hreg = TARGET_HARD_REG_ALLOC_ORDER (n);
#else
    hreg = n;
#endif
    if (hreg_mask_bit_p (conflict, hreg)) continue;
    if (!target_hard_reg_type_ok_p (hreg, type) || target_fixed_hard_reg_p (hreg)) continue;
    if ((nregs = target_locs_num (hreg, type)) > 1) {
#ifdef TARGET_HARD_REG_ALLOC_ORDER
      if (target_nth_loc (hreg, type, nregs - 1) > MAX_HARD_REG) continue;
#else
      if (target_nth_loc (hreg, type, nregs - 1) > MAX_HARD_REG) break;
#endif
      for (k = nregs - 1; k > 0; k--) {
        curr_hreg = target_nth_loc (hreg, type, k);
        if (target_fixed_hard_reg_p (curr_hreg) || hreg_mask_bit_p (conflict, curr_hreg)) break;
      }
      if (k > 0) continue;
    }
    if (best_hreg == MIR_NON_VAR
        || (best_saved_p && bitmap_bit_p (call_used_hard_regs[MIR_T_UNDEF], hreg))) {
      best_hreg = hreg;
      best_saved_p = !bitmap_bit_p (call_used_hard_regs[MIR_T_UNDEF], hreg);
    }
  }
  return best_hreg;
}

/* O0/O1 assign: hard-reg masks per point + always-new stack slots (no stack
   reuse via fat used_locs bitmaps).  Correct and far cheaper on huge funcs. */
static void assign_simplified (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t best_loc, i, reg, var, max_var = get_max_var (gen_ctx);
  MIR_type_t type;
  int slots_num, nregs, j;
  live_range_t start_lr, lr;
  size_t length, npoints;
  allocno_info_t allocno_info;
  MIR_func_t func = curr_func_item->u.func;
  bitmap_t global_hard_regs = _MIR_get_module_global_var_hard_regs (ctx, curr_func_item->module);
  hreg_mask_t *hreg_at, conflict, loc_mask;
  size_t nel;
  bitmap_iterator_t bi;

  func_stack_slots_num = 0;
  curr_reg_infos = VARR_ADDR (reg_info_t, curr_cfg->reg_info);
  VARR_TRUNC (MIR_reg_t, reg_renumber, 0);
  for (i = 0; i <= max_var; i++) VARR_PUSH (MIR_reg_t, reg_renumber, MIR_NON_VAR);
  VARR_TRUNC (allocno_info_t, sorted_regs, 0);
  allocno_info.reg_infos = curr_reg_infos;
  start_mem_loc = MAX_HARD_REG + 1;
  for (reg = MAX_HARD_REG + 1; reg <= max_var; reg++) {
    allocno_info.reg = reg;
    allocno_info.tied_reg_p = bitmap_bit_p (tied_regs, reg);
    if (bitmap_bit_p (addr_regs, reg)
#if !MIR_NO_DBINFO
        || bitmap_bit_p (debug_home_regs, reg)
#endif
    ) {
      type = MIR_reg_type (ctx, reg - MAX_HARD_REG, func);
      best_loc = get_new_stack_slot (gen_ctx, type, &slots_num);
      VARR_SET (MIR_reg_t, reg_renumber, reg, best_loc);
      start_mem_loc = best_loc + slots_num;
      continue;
    }
    VARR_PUSH (allocno_info_t, sorted_regs, allocno_info);
    for (length = 0, lr = VARR_GET (live_range_t, var_live_ranges, reg); lr != NULL; lr = lr->next)
      length += lr->finish - lr->start + 1;
    curr_reg_infos[reg].live_length = length;
  }

  npoints = (size_t) curr_point + 1;
  hreg_at = gen_malloc (gen_ctx, npoints * sizeof (hreg_mask_t));
  memset (hreg_at, 0, npoints * sizeof (hreg_mask_t));
  if (global_hard_regs != NULL) {
    hreg_mask_t g;
    hreg_mask_clear (&g);
    FOREACH_BITMAP_BIT (bi, global_hard_regs, nel) {
      if (nel <= MAX_HARD_REG) hreg_mask_set (&g, (unsigned) nel);
    }
    for (size_t p = 0; p < npoints; p++) hreg_at[p] = g;
  }
  /* Seed hard-reg live ranges (machine regs already in the IR). */
  for (i = 0; i <= MAX_HARD_REG; i++) {
    for (lr = VARR_GET (live_range_t, var_live_ranges, i); lr != NULL; lr = lr->next)
      for (j = lr->start; j <= lr->finish; j++) hreg_mask_set (&hreg_at[j], i);
  }

  nregs = (int) VARR_LENGTH (allocno_info_t, sorted_regs);
  qsort (VARR_ADDR (allocno_info_t, sorted_regs), nregs, sizeof (allocno_info_t),
         allocno_info_compare_func);
  bitmap_clear (func_used_hard_regs);

  for (int n = 0; n < nregs; n++) {
    if (gen_profile_enabled () && n > 0 && (n % 2000) == 0) {
      fprintf (stderr, "  PROF   assign_simpl progress %d/%d stack_slots=%u rss=%ld KB\n", n, nregs,
               (unsigned) func_stack_slots_num, gen_profile_rss_kb ());
      fflush (stderr);
    }
    reg = VARR_GET (allocno_info_t, sorted_regs, n).reg;
    if (VARR_GET (MIR_reg_t, reg_renumber, reg) != MIR_NON_VAR) continue;
    type = MIR_reg_type (ctx, reg - MAX_HARD_REG, func);
    if (VARR_GET (allocno_info_t, sorted_regs, n).tied_reg_p) {
      const char *hard_reg_name = MIR_reg_hard_reg_name (ctx, reg - MAX_HARD_REG, func);
      int hard_reg = _MIR_get_hard_reg (ctx, hard_reg_name);
      gen_assert (hard_reg >= 0 && hard_reg <= MAX_HARD_REG
                  && target_locs_num (hard_reg, type) == 1);
      VARR_SET (MIR_reg_t, reg_renumber, reg, (MIR_reg_t) hard_reg);
      if (hard_reg_name == NULL) setup_used_hard_regs (gen_ctx, type, (MIR_reg_t) hard_reg);
      loc_mask = hreg_mask_from_loc (type, (MIR_reg_t) hard_reg);
      for (lr = VARR_GET (live_range_t, var_live_ranges, reg); lr != NULL; lr = lr->next)
        for (j = lr->start; j <= lr->finish; j++) hreg_mask_ior_into (&hreg_at[j], &loc_mask);
      continue;
    }
    var = reg;
    if ((start_lr = VARR_GET (live_range_t, var_live_ranges, var)) == NULL) continue;
    hreg_mask_clear (&conflict);
    for (lr = start_lr; lr != NULL; lr = lr->next)
      for (j = lr->start; j <= lr->finish; j++) hreg_mask_ior_into (&conflict, &hreg_at[j]);
    best_loc = get_hard_reg_from_mask (gen_ctx, type, &conflict);
    if (best_loc != MIR_NON_VAR) {
      setup_used_hard_regs (gen_ctx, type, best_loc);
      loc_mask = hreg_mask_from_loc (type, best_loc);
      for (lr = start_lr; lr != NULL; lr = lr->next)
        for (j = lr->start; j <= lr->finish; j++) hreg_mask_ior_into (&hreg_at[j], &loc_mask);
    } else {
      /* No hard reg: fresh stack slot.  Skipping stack-slot reuse avoids
         growing per-point bitmaps with thousands of stack ids (the old assign
         bottleneck on c2mir check/gen).  Frame is larger but still linear. */
      best_loc = get_new_stack_slot (gen_ctx, type, &slots_num);
    }
    VARR_SET (MIR_reg_t, reg_renumber, reg, best_loc);
    DEBUG (2, {
      fprintf (debug_file, " Assigning (simpl) to %s:reg=%3u -- %lu\n",
               MIR_reg_name (ctx, reg - MAX_HARD_REG, func), reg, (unsigned long) best_loc);
    });
  }
  gen_free (gen_ctx, hreg_at);
}

static void assign (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t best_loc, i, reg, var, max_var = get_max_var (gen_ctx);
  MIR_type_t type;
  int slots_num;
  int j, k, simple_loc_update_p, reserve_p, nregs;
  live_range_t start_lr, lr;
  bitmap_t bm;
  size_t length;
  bitmap_t *used_locs_addr, *busy_used_locs_addr;
  allocno_info_t allocno_info;
  MIR_func_t func = curr_func_item->u.func;
  bitmap_t global_hard_regs = _MIR_get_module_global_var_hard_regs (ctx, curr_func_item->module);
  const char *msg;
  const int simplified_p = ONLY_SIMPLIFIED_RA || optimize_level < 2 || jmpi_p;
  bitmap_t conflict_locs = conflict_locs1, spill_lr_starts = temp_bitmap2;

  if (simplified_p) {
    assign_simplified (gen_ctx);
    return;
  }

  func_stack_slots_num = 0;
  curr_reg_infos = VARR_ADDR (reg_info_t, curr_cfg->reg_info);
  VARR_TRUNC (MIR_reg_t, reg_renumber, 0);
  for (i = 0; i <= max_var; i++) {
    VARR_PUSH (MIR_reg_t, reg_renumber, MIR_NON_VAR);
  }
  /* max_var for func */
  VARR_TRUNC (allocno_info_t, sorted_regs, 0);
  allocno_info.reg_infos = curr_reg_infos;
  start_mem_loc = MAX_HARD_REG + 1;
  for (reg = MAX_HARD_REG + 1; reg <= max_var; reg++) {
    allocno_info.reg = reg;
    allocno_info.tied_reg_p = bitmap_bit_p (tied_regs, reg);
    if (bitmap_bit_p (addr_regs, reg)
#if !MIR_NO_DBINFO
        /* -g: keep source-named variables in a fixed stack home so they have a
           stable, addressable location for the debugger (see record_dbvar
           locations and target_machinize's forced frame pointer). */
        || bitmap_bit_p (debug_home_regs, reg)
#endif
    ) {
      type = MIR_reg_type (gen_ctx->ctx, reg - MAX_HARD_REG, func);
      best_loc = get_new_stack_slot (gen_ctx, type, &slots_num);
      VARR_SET (MIR_reg_t, reg_renumber, reg, best_loc);
      start_mem_loc = best_loc + slots_num;
      DEBUG (2, {
        fprintf (debug_file, " Assigning to addressable %s:reg=%3u (freq %-3ld) -- %lu\n",
                 MIR_reg_name (gen_ctx->ctx, reg - MAX_HARD_REG, func), reg,
                 curr_reg_infos[reg].freq, (unsigned long) best_loc);
      });
      continue;
    }
    VARR_PUSH (allocno_info_t, sorted_regs, allocno_info);
    for (length = 0, lr = VARR_GET (live_range_t, var_live_ranges, reg); lr != NULL; lr = lr->next)
      length += lr->finish - lr->start + 1;
    curr_reg_infos[reg].live_length = length;
  }
  {
    double _pt = real_usec_time ();
    for (int n = 0; n <= curr_point && n < (int) VARR_LENGTH (bitmap_t, used_locs); n++)
      bitmap_clear (VARR_GET (bitmap_t, used_locs, n));
    while ((int) VARR_LENGTH (bitmap_t, used_locs) <= curr_point) {
      bm = bitmap_create2 (alloc, 64);
      VARR_PUSH (bitmap_t, used_locs, bm);
    }
    gen_profile_mark ("  RA.assign.init_used_locs", _pt);
  }
  size_t npoints = (size_t) curr_point + 1;
  hreg_mask_t *hreg_used_at = gen_malloc (gen_ctx, npoints * sizeof (hreg_mask_t));
  hreg_mask_t *hreg_busy_at = gen_malloc (gen_ctx, npoints * sizeof (hreg_mask_t));
  memset (hreg_used_at, 0, npoints * sizeof (hreg_mask_t));
  memset (hreg_busy_at, 0, npoints * sizeof (hreg_mask_t));
  if (global_hard_regs != NULL) {
    hreg_mask_t g;
    size_t nel;
    bitmap_iterator_t bi;
    hreg_mask_clear (&g);
    FOREACH_BITMAP_BIT (bi, global_hard_regs, nel) {
      if (nel <= MAX_HARD_REG) hreg_mask_set (&g, (unsigned) nel);
    }
    for (size_t p = 0; p < npoints; p++) hreg_used_at[p] = hreg_busy_at[p] = g;
  }
  nregs = (int) VARR_LENGTH (allocno_info_t, sorted_regs);
  qsort (VARR_ADDR (allocno_info_t, sorted_regs), nregs, sizeof (allocno_info_t),
         allocno_info_compare_func);
  used_locs_addr = VARR_ADDR (bitmap_t, used_locs);
  (void) busy_used_locs_addr;
  /* Mark ranges used by hard regs for pseudo reg splitting: */
  for (i = 0; i <= MAX_HARD_REG; i++) {
    for (lr = VARR_GET (live_range_t, var_live_ranges, i); lr != NULL; lr = lr->next)
      for (j = lr->start; j <= lr->finish; j++) {
        hreg_mask_set (&hreg_used_at[j], i);
        hreg_mask_set (&hreg_busy_at[j], i);
      }
  }
  bitmap_clear (func_used_hard_regs);
  if (!simplified_p) { /* see the note in build_ssa on clear vs recreate */
    HTAB_DESTROY (lr_gap_t, lr_gap_tab);
    HTAB_CREATE (lr_gap_t, lr_gap_tab, alloc, 1024, lr_gap_hash, lr_gap_eq, NULL);
  }
  for (int n = 0; n < nregs; n++) { /* hard reg and stack slot assignment */
    if (gen_profile_enabled () && n > 0 && (n % 500) == 0) {
      fprintf (stderr, "  PROF   assign progress %d/%d stack_slots=%u rss=%ld KB\n", n, nregs,
               (unsigned) func_stack_slots_num, gen_profile_rss_kb ());
      fflush (stderr);
    }
    reg = VARR_GET (allocno_info_t, sorted_regs, n).reg;
    if (VARR_GET (MIR_reg_t, reg_renumber, reg) != MIR_NON_VAR) continue;
    type = MIR_reg_type (gen_ctx->ctx, reg - MAX_HARD_REG, func);
    if (VARR_GET (allocno_info_t, sorted_regs, n).tied_reg_p) {
      const char *hard_reg_name = MIR_reg_hard_reg_name (ctx, reg - MAX_HARD_REG, func);
      int hard_reg = _MIR_get_hard_reg (ctx, hard_reg_name);
      gen_assert (hard_reg >= 0 && hard_reg <= MAX_HARD_REG
                  && target_locs_num (hard_reg, type) == 1);
      VARR_SET (MIR_reg_t, reg_renumber, reg, hard_reg);
#ifndef NDEBUG
      for (lr = VARR_GET (live_range_t, var_live_ranges, reg); lr != NULL; lr = lr->next)
        for (j = lr->start; j <= lr->finish; j++)
          gen_assert (hreg_mask_bit_p (&hreg_used_at[j], (unsigned) hard_reg));
#endif
      if (hard_reg_name == NULL) setup_used_hard_regs (gen_ctx, type, hard_reg);
      DEBUG (2, {
        fprintf (debug_file, " Assigning to global %s:reg=%3u (freq %-3ld) -- %lu\n",
                 MIR_reg_name (gen_ctx->ctx, reg - MAX_HARD_REG, func), reg,
                 curr_reg_infos[reg].freq, (unsigned long) hard_reg);
      });
      continue;
    }
    var = reg;
    if ((start_lr = VARR_GET (live_range_t, var_live_ranges, var)) == NULL) continue;
    hreg_mask_t hconflict;
    hreg_mask_clear (&hconflict);
    for (lr = start_lr; lr != NULL; lr = lr->next)
      for (j = lr->start; j <= lr->finish; j++) hreg_mask_ior_into (&hconflict, &hreg_used_at[j]);
    msg = "";
    VARR_TRUNC (lr_gap_t, spill_gaps, 0);
    if ((best_loc = get_hard_reg_from_mask (gen_ctx, type, &hconflict)) != MIR_NON_VAR) {
      setup_used_hard_regs (gen_ctx, type, best_loc);
    } else if (!simplified_p
               && ((best_loc = get_hard_reg_with_split (gen_ctx, reg, type, start_lr,
                                                        hreg_used_at, hreg_busy_at))
                   != MIR_NON_VAR)) {
      /* try to use gaps in already allocated pseudos or given pseudo: */
      setup_used_hard_regs (gen_ctx, type, best_loc);
      msg = "(with splitting live ranges)";
    } else {
      bitmap_clear (conflict_locs);
      for (lr = start_lr; lr != NULL; lr = lr->next)
        for (j = lr->start; j <= lr->finish; j++)
          bitmap_ior (conflict_locs, conflict_locs, used_locs_addr[j]);
      best_loc = get_stack_loc (gen_ctx, start_mem_loc, type, conflict_locs, &slots_num);
    }
    DEBUG (2, {
      fprintf (debug_file, " Assigning %s to %s:reg=%3u (freq %-3ld) -- %lu\n", msg,
               MIR_reg_name (gen_ctx->ctx, reg - MAX_HARD_REG, func), reg, curr_reg_infos[reg].freq,
               (unsigned long) best_loc);
      fprintf (debug_file, "  live range: ");
      print_live_ranges (gen_ctx, start_lr);
    });
    bitmap_clear (spill_lr_starts);
    while (VARR_LENGTH (lr_gap_t, spill_gaps) != 0) {
      lr_gap_t lr_gap = VARR_POP (lr_gap_t, spill_gaps);
      DEBUG (4, {
        fprintf (debug_file, "   Splitting lr gap: r%d%s, h%d [%d..%d]\n", lr_gap.reg,
                 lr_gap.reg == reg ? "*" : "", lr_gap.hreg, lr_gap.lr->start, lr_gap.lr->finish);
      });
      for (lr_bb_t lr_bb = lr_gap.lr->lr_bb; lr_bb != NULL; lr_bb = lr_bb->next)
        bitmap_set_bit_p (lr_bb->bb->spill_gen, lr_gap.reg);
      if (lr_gap.reg == reg) {
        bitmap_set_bit_p (spill_lr_starts, lr_gap.lr->start);
        continue; /* spilled gap of the current reg */
      }
      slots_num = target_locs_num (lr_gap.hreg, lr_gap.type);
      for (k = 0; k < slots_num; k++) {
        MIR_reg_t curr_hr = target_nth_loc (lr_gap.hreg, lr_gap.type, k);
        delete_lr_gap (gen_ctx, curr_hr, lr_gap.lr);
        for (j = lr_gap.lr->start; j <= lr_gap.lr->finish; j++)
          hreg_mask_clr (&hreg_used_at[j], (unsigned) curr_hr);
      }
    }
    VARR_SET (MIR_reg_t, reg_renumber, reg, best_loc);
    slots_num = target_locs_num (best_loc, type);
    simple_loc_update_p = simplified_p || best_loc > MAX_HARD_REG;
    if (best_loc > MAX_HARD_REG) {
      for (lr = VARR_GET (live_range_t, var_live_ranges, var); lr != NULL; lr = lr->next)
        for (j = lr->start; j <= lr->finish; j++)
          for (k = 0; k < slots_num; k++)
            bitmap_set_bit_p (used_locs_addr[j], target_nth_loc (best_loc, type, k));
    } else {
      hreg_mask_t loc_mask = hreg_mask_from_loc (type, best_loc);
      for (lr = VARR_GET (live_range_t, var_live_ranges, var); lr != NULL; lr = lr->next) {
        if ((reserve_p = simple_loc_update_p || !bitmap_bit_p (spill_lr_starts, lr->start))) {
          for (j = lr->start; j <= lr->finish; j++) hreg_mask_ior_into (&hreg_used_at[j], &loc_mask);
        }
        if (simple_loc_update_p) continue;
        if (lr->lr_bb == NULL) {
          for (j = lr->start; j <= lr->finish; j++) hreg_mask_ior_into (&hreg_busy_at[j], &loc_mask);
        } else if (reserve_p) {
          for (k = 0; k < slots_num; k++) {
            MIR_reg_t hr = target_nth_loc (best_loc, type, k);
            DEBUG (4, {
              fprintf (debug_file, "    Adding lr gap: r%d, h%d [%d..%d]\n", reg, hr, lr->start,
                       lr->finish);
            });
            insert_lr_gap (gen_ctx, hr, type, reg, lr);
          }
        }
      }
    }
  }
  gen_free (gen_ctx, hreg_busy_at);
  gen_free (gen_ctx, hreg_used_at);
}

/* Add store (st_p) or load of hard_reg with data mode to/from memory
   loc using temp_hard_reg for addressing an put it before after anchor.  */
static MIR_reg_t add_ld_st (gen_ctx_t gen_ctx, MIR_op_t *mem_op, MIR_reg_t loc, MIR_reg_t base_reg,
                            MIR_op_mode_t data_mode, MIR_reg_t hard_reg, int st_p,
                            MIR_reg_t temp_hard_reg, MIR_insn_t anchor, int after_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_disp_t offset;
  MIR_insn_code_t code;
  MIR_insn_t new_insn, new_insns[3];
  MIR_type_t type;
  bb_insn_t bb_insn, new_bb_insn;
  MIR_op_t hard_reg_op;
  size_t n;

  gen_assert (temp_hard_reg != MIR_NON_VAR);
  type = mode2type (data_mode);
  code = (type == MIR_T_I64 ? MIR_MOV
          : type == MIR_T_F ? MIR_FMOV
          : type == MIR_T_D ? MIR_DMOV
                            : MIR_LDMOV);
  if (hard_reg != MIR_NON_VAR) setup_used_hard_regs (gen_ctx, type, hard_reg);
  offset = target_get_stack_slot_offset (gen_ctx, type, loc - MAX_HARD_REG - 1);
  n = 0;
  if (target_valid_mem_offset_p (gen_ctx, type, offset)) {
    *mem_op = _MIR_new_var_mem_op (ctx, type, offset, base_reg, MIR_NON_VAR, 0);
  } else {
    new_insns[0] = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, temp_hard_reg),
                                 MIR_new_int_op (ctx, offset));
    new_insns[1]
      = MIR_new_insn (ctx, MIR_ADD, _MIR_new_var_op (ctx, temp_hard_reg),
                      _MIR_new_var_op (ctx, temp_hard_reg), _MIR_new_var_op (ctx, base_reg));
    n = 2;
    *mem_op = _MIR_new_var_mem_op (ctx, type, 0, temp_hard_reg, MIR_NON_VAR, 0);
  }
  if (hard_reg == MIR_NON_VAR) return hard_reg; /* LD vars can be always kept in memory */
  hard_reg_op = _MIR_new_var_op (ctx, hard_reg);
  if (!st_p) {
    new_insns[n++] = MIR_new_insn (ctx, code, hard_reg_op, *mem_op);
  } else {
    new_insns[n++] = MIR_new_insn (ctx, code, *mem_op, hard_reg_op);
  }
  DEBUG (2, {
    bb_t bb = get_insn_bb (gen_ctx, anchor);
    fprintf (debug_file, "    Adding %s insn ", after_p ? "after" : "before");
    fprintf (debug_file, " (in BB %lu", (unsigned long) bb->index);
    if (optimize_level == 0 || bb->loop_node == NULL)
      fprintf (debug_file, ") ");
    else
      fprintf (debug_file, ", level %d) ", bb_loop_level (bb));
    MIR_output_insn (ctx, debug_file, anchor, curr_func_item->u.func, FALSE);
    fprintf (debug_file, ":\n");
    for (size_t i = 0; i < n; i++) {
      fprintf (debug_file, "      ");
      MIR_output_insn (ctx, debug_file, new_insns[i], curr_func_item->u.func, TRUE);
    }
  });
  if (after_p) {
    for (size_t i = 0, j = n - 1; i < j; i++, j--) { /* reverse for subsequent correct insertion: */
      new_insn = new_insns[i];
      new_insns[i] = new_insns[j];
      new_insns[j] = new_insn;
    }
  }
  for (size_t i = 0; i < n; i++) {
    new_insn = new_insns[i];
    if (after_p)
      MIR_insert_insn_after (ctx, curr_func_item, anchor, new_insn);
    else
      MIR_insert_insn_before (ctx, curr_func_item, anchor, new_insn);
    if (optimize_level == 0) {
      new_insn->data = get_insn_data_bb (anchor);
    } else {
      bb_insn = anchor->data;
      new_bb_insn = create_bb_insn (gen_ctx, new_insn, bb_insn->bb);
      if (after_p)
        DLIST_INSERT_AFTER (bb_insn_t, bb_insn->bb->bb_insns, bb_insn, new_bb_insn);
      else
        DLIST_INSERT_BEFORE (bb_insn_t, bb_insn->bb->bb_insns, bb_insn, new_bb_insn);
    }
  }
  return hard_reg;
}

/* Collect pseudo regs whose sole definition is `mov reg, int_const`.  A
   spilled const reg needs no stack traffic: rewrite drops the def store and
   each use either folds the immediate into the insn or rematerializes it
   with a mov.  Conservative: any other (or second) out-def or an address-of
   kills the reg. */
static void collect_remat_consts (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t insn;
  MIR_reg_t max_var = get_max_var (gen_ctx), reg;
  size_t i, nops;

  remat_const_regs = bitmap_create2 (gen_alloc (gen_ctx), max_var + 1);
  remat_killed = bitmap_create2 (gen_alloc (gen_ctx), max_var + 1);
  VARR_TRUNC (uint64_t, remat_vals, 0);
  for (reg = 0; reg <= max_var; reg++) VARR_PUSH (uint64_t, remat_vals, 0);
  for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
       insn = DLIST_NEXT (MIR_insn_t, insn)) {
    if (MIR_addr_code_p (insn->code) && insn->ops[1].mode == MIR_OP_VAR
        && insn->ops[1].u.var > MAX_HARD_REG && insn->ops[1].u.var <= max_var) {
      /* address-taken: the slot is the value; remat would bypass it */
      bitmap_clear_bit_p (remat_const_regs, insn->ops[1].u.var);
      bitmap_set_bit_p (remat_killed, insn->ops[1].u.var);
    }
    if (insn->code == MIR_MOV && insn->ops[0].mode == MIR_OP_VAR
        && (insn->ops[1].mode == MIR_OP_INT || insn->ops[1].mode == MIR_OP_UINT)) {
      reg = insn->ops[0].u.var;
      if (reg > MAX_HARD_REG && reg <= max_var
#if !MIR_NO_DBINFO
          /* -g: a debugger reads the variable from its home; keep the store */
          && !bitmap_bit_p (debug_home_regs, reg)
#endif
      ) {
        if (bitmap_bit_p (remat_const_regs, reg)) { /* second const def */
          bitmap_clear_bit_p (remat_const_regs, reg);
          bitmap_set_bit_p (remat_killed, reg);
        } else if (!bitmap_bit_p (remat_killed, reg)) {
          bitmap_set_bit_p (remat_const_regs, reg);
          VARR_SET (uint64_t, remat_vals, reg,
                    insn->ops[1].mode == MIR_OP_INT ? (uint64_t) insn->ops[1].u.i
                                                    : insn->ops[1].u.u);
        }
      }
      continue;
    }
    nops = MIR_insn_nops (ctx, insn);
    for (i = 0; i < nops; i++) {
      int out_p;

      if (insn->ops[i].mode != MIR_OP_VAR) continue;
      MIR_insn_op_mode (ctx, insn, i, &out_p);
      if (!out_p) continue;
      reg = insn->ops[i].u.var;
      if (reg <= MAX_HARD_REG || reg > max_var) continue;
      bitmap_clear_bit_p (remat_const_regs, reg);
      bitmap_set_bit_p (remat_killed, reg);
    }
  }
}

static int remat_const_reg_p (gen_ctx_t gen_ctx, MIR_reg_t reg) {
  return remat_const_regs != NULL && reg > MAX_HARD_REG && reg <= get_max_var (gen_ctx)
         && bitmap_bit_p (remat_const_regs, reg);
}

static MIR_reg_t get_reload_hreg (gen_ctx_t gen_ctx, MIR_reg_t var, MIR_reg_t type, int out_p) {
  MIR_reg_t hr;
  insn_reload_t *reloads = out_p ? out_reloads : in_reloads;
  int rld_num = 0, *reloads_num = out_p ? &out_reloads_num : &in_reloads_num;

  for (int i = 0; i < *reloads_num; i++) {
    if (var != MIR_NON_VAR && reloads[i].var == var) return reloads[i].hreg;
    if (rld_num == 0 && reloads[i].hreg == get_temp_hard_reg (type, TRUE))
      rld_num = 1;
    else if (reloads[i].hreg == get_temp_hard_reg (type, FALSE))
      rld_num = 2;
  }
  gen_assert (rld_num <= 1);
  hr = get_temp_hard_reg (type, rld_num == 0);
  rld_num = (*reloads_num)++;
  gen_assert (rld_num < MAX_INSN_RELOADS);
  reloads[rld_num].var = var;
  reloads[rld_num].type = type;
  reloads[rld_num].hreg = hr;
  return hr;
}

/* Return hard reg to use in insn instead of pseudo (reg) with given data_mode.
   If reg got a stack slot (will be in *mem_op after the call), add load or store insn
   from this slot depending on out_p using base_reg and possibly a temp hard reg
   depending on out_p.  */
static MIR_reg_t change_reg (gen_ctx_t gen_ctx, MIR_op_t *mem_op, MIR_reg_t reg, MIR_reg_t base_reg,
                             MIR_op_mode_t data_mode, MIR_insn_t insn, int out_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t loc = VARR_GET (MIR_reg_t, reg_renumber, reg);
  if (loc <= MAX_HARD_REG) return loc;
  MIR_type_t type = MIR_reg_type (ctx, reg - MAX_HARD_REG, curr_func_item->u.func);
  if (!out_p && remat_const_reg_p (gen_ctx, reg)) {
    /* Spilled constant: rematerialize the immediate instead of a stack reload. */
    MIR_reg_t hr = get_reload_hreg (gen_ctx, reg, type, out_p);
    MIR_insn_t mov_insn
      = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, hr),
                      MIR_new_int_op (ctx, (int64_t) VARR_GET (uint64_t, remat_vals, reg)));

    setup_used_hard_regs (gen_ctx, MIR_T_I64, hr);
    gen_add_insn_before (gen_ctx, insn, mov_insn);
    return hr;
  }
  MIR_reg_t reload_hreg = get_reload_hreg (gen_ctx, reg, type, out_p);
  MIR_reg_t temp_addr_hreg
    = (out_p || type != MIR_T_I64 ? get_reload_hreg (gen_ctx, MIR_NON_VAR, MIR_T_I64, out_p)
                                  : reload_hreg);
  gen_assert (!MIR_addr_code_p (insn->code));
  return add_ld_st (gen_ctx, mem_op, loc, base_reg, data_mode, reload_hreg, out_p, temp_addr_hreg,
                    insn, out_p);
}

static void update_live (MIR_reg_t var, int out_p, bitmap_t live) {
  if (out_p) {
    bitmap_clear_bit_p (live, var);
  } else {
    bitmap_set_bit_p (live, var);
  }
}

static int get_spill_mem_loc (gen_ctx_t gen_ctx, MIR_reg_t reg) {
  MIR_context_t ctx = gen_ctx->ctx;
  int slots_num;
  MIR_type_t type;
  MIR_reg_t var, slot;
  live_range_t lr;
  bitmap_t conflict_locs = conflict_locs1;
  bitmap_t *used_locs_addr = VARR_ADDR (bitmap_t, used_locs);
  spill_cache_el_t *spill_cache_addr = VARR_ADDR (spill_cache_el_t, spill_cache);
  gen_assert (reg != MIR_NON_VAR && reg < VARR_LENGTH (spill_cache_el_t, spill_cache));
  if (spill_cache_addr[reg].age == spill_cache_age) return spill_cache_addr[reg].slot;
  bitmap_clear (conflict_locs);
  var = reg;
  for (lr = VARR_GET (live_range_t, var_live_ranges, var); lr != NULL; lr = lr->next)
    for (int j = lr->start; j <= lr->finish; j++)
      bitmap_ior (conflict_locs, conflict_locs, used_locs_addr[j]);
  type = MIR_reg_type (ctx, reg - MAX_HARD_REG, curr_func_item->u.func);
  spill_cache_addr[reg].slot = slot
    = get_stack_loc (gen_ctx, start_mem_loc, type, conflict_locs, &slots_num);
  spill_cache_addr[reg].age = spill_cache_age;
  for (lr = VARR_GET (live_range_t, var_live_ranges, var); lr != NULL; lr = lr->next)
    for (int j = lr->start; j <= lr->finish; j++)
      for (int k = 0; k < slots_num; k++)
        bitmap_set_bit_p (used_locs_addr[j], target_nth_loc (slot, type, k));
  return slot;
}

/* Add spill or restore (restore_p) of pseudo (reg) assigned to hard reg and
   put the insns after anchor.  Use base_reg to address the stack lot.  */
static void spill_restore_reg (gen_ctx_t gen_ctx, MIR_reg_t reg, MIR_reg_t base_reg,
                               MIR_insn_t anchor, int after_p, int restore_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t mem_loc;
  MIR_op_t mem_op;
  MIR_type_t type = MIR_reg_type (ctx, reg - MAX_HARD_REG, curr_func_item->u.func);
  MIR_op_mode_t data_mode = type2mode (type);
  MIR_reg_t hard_reg = VARR_GET (MIR_reg_t, reg_renumber, reg);
  gen_assert (hard_reg <= MAX_HARD_REG);
  if (remat_const_reg_p (gen_ctx, reg)) {
    /* Const reg: no store is ever needed; a restore rematerializes the
       immediate into the assigned hard reg. */
    if (restore_p) {
      MIR_insn_t new_insn
        = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, hard_reg),
                        MIR_new_int_op (ctx, (int64_t) VARR_GET (uint64_t, remat_vals, reg)));
      bb_insn_t bb_insn, new_bb_insn;

      if (after_p)
        MIR_insert_insn_after (ctx, curr_func_item, anchor, new_insn);
      else
        MIR_insert_insn_before (ctx, curr_func_item, anchor, new_insn);
      if (optimize_level == 0) {
        new_insn->data = get_insn_data_bb (anchor);
      } else {
        bb_insn = anchor->data;
        new_bb_insn = create_bb_insn (gen_ctx, new_insn, bb_insn->bb);
        if (after_p)
          DLIST_INSERT_AFTER (bb_insn_t, bb_insn->bb->bb_insns, bb_insn, new_bb_insn);
        else
          DLIST_INSERT_BEFORE (bb_insn_t, bb_insn->bb->bb_insns, bb_insn, new_bb_insn);
      }
    }
    return;
  }
  mem_loc = get_spill_mem_loc (gen_ctx, reg);
  DEBUG (2, { fprintf (debug_file, "    %s r%d:", restore_p ? "Restore" : "Spill", reg); });
  add_ld_st (gen_ctx, &mem_op, mem_loc, base_reg, data_mode, hard_reg, !restore_p,
             TEMP_INT_HARD_REG1, anchor, after_p);
}

static void reload_addr (gen_ctx_t gen_ctx, MIR_insn_t insn, int in_mem_op_num, int out_mem_op_num,
                         MIR_reg_t base_reg) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_op_t mem_op, temp_op1, temp_op2, *ops = insn->ops;
  gen_assert (in_mem_op_num >= 0 || out_mem_op_num >= 0);
  int op_num = out_mem_op_num >= 0 ? out_mem_op_num : in_mem_op_num;
  MIR_reg_t base = ops[op_num].u.var_mem.base, index = ops[op_num].u.var_mem.index;
  MIR_insn_t new_insn;
  gen_assert (in_mem_op_num < 0 || out_mem_op_num < 0
              || MIR_op_eq_p (ctx, ops[in_mem_op_num], ops[out_mem_op_num]));
  add_ld_st (gen_ctx, &mem_op, VARR_GET (MIR_reg_t, reg_renumber, base), base_reg, MIR_OP_INT,
             TEMP_INT_HARD_REG1, FALSE, TEMP_INT_HARD_REG1, insn, FALSE);
  add_ld_st (gen_ctx, &mem_op, VARR_GET (MIR_reg_t, reg_renumber, index), base_reg, MIR_OP_INT,
             TEMP_INT_HARD_REG2, FALSE, TEMP_INT_HARD_REG2, insn, FALSE);
  temp_op1 = _MIR_new_var_op (ctx, TEMP_INT_HARD_REG1);
  temp_op2 = _MIR_new_var_op (ctx, TEMP_INT_HARD_REG2);
  if (ops[op_num].u.var_mem.scale != 1) {
    new_insn = MIR_new_insn (ctx, MIR_LSH, temp_op2, temp_op2,
                             MIR_new_int_op (ctx, gen_int_log2 (ops[op_num].u.var_mem.scale)));
    gen_add_insn_before (gen_ctx, insn, new_insn);
    /* continuation of debug output in add_ld_st: */
    DEBUG (2, {
      fprintf (debug_file, "      ");
      MIR_output_insn (ctx, debug_file, new_insn, curr_func_item->u.func, TRUE);
    });
  }
  new_insn = MIR_new_insn (ctx, MIR_ADD, temp_op1, temp_op1, temp_op2);
  gen_add_insn_before (gen_ctx, insn, new_insn);
  DEBUG (2, {
    fprintf (debug_file, "      ");
    MIR_output_insn (ctx, debug_file, new_insn, curr_func_item->u.func, TRUE);
  });
  if (out_mem_op_num >= 0) {
    ops[out_mem_op_num].u.var_mem.base = TEMP_INT_HARD_REG1;
    ops[out_mem_op_num].u.var_mem.index = MIR_NON_VAR;
  }
  if (in_mem_op_num >= 0) {
    ops[in_mem_op_num].u.var_mem.base = TEMP_INT_HARD_REG1;
    ops[in_mem_op_num].u.var_mem.index = MIR_NON_VAR;
  }
}

struct rewrite_data {
  bb_t bb;
  bitmap_t live, regs_to_save;
};

#define MAX_INSN_RELOAD_MEM_OPS 4
static int try_spilled_reg_mem (gen_ctx_t gen_ctx, MIR_insn_t insn, int nop, MIR_reg_t loc,
                                MIR_reg_t base_reg) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_op_t *op = &insn->ops[nop];
  MIR_type_t type = MIR_reg_type (ctx, op->u.var - MAX_HARD_REG, curr_func_item->u.func);
  MIR_disp_t offset = target_get_stack_slot_offset (gen_ctx, type, loc - MAX_HARD_REG - 1);
  if (!target_valid_mem_offset_p (gen_ctx, type, offset)) return FALSE;
  MIR_reg_t reg = op->u.var;
  MIR_op_t saved_op = *op;
  MIR_op_t mem_op = _MIR_new_var_mem_op (ctx, type, offset, base_reg, MIR_NON_VAR, 0);
  int n = 0, op_nums[MAX_INSN_RELOAD_MEM_OPS];
  for (int i = nop; i < (int) insn->nops; i++)
    if (insn->ops[i].mode == MIR_OP_VAR && insn->ops[i].u.var == reg) {
      insn->ops[i] = mem_op;
      gen_assert (n < MAX_INSN_RELOAD_MEM_OPS);
      op_nums[n++] = i;
    }
  if (target_insn_ok_p (gen_ctx, insn)) return TRUE;
  for (int i = 0; i < n; i++) insn->ops[op_nums[i]] = saved_op;
  return FALSE;
}

static void transform_addr (gen_ctx_t gen_ctx, MIR_insn_t insn, MIR_reg_t base_reg) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_reg_t reg, temp_hard_reg, loc;
  MIR_type_t type;
  MIR_disp_t offset;
  MIR_insn_t new_insn1, new_insn2;
  gen_assert (MIR_addr_code_p (insn->code));
  gen_assert (insn->ops[1].mode == MIR_OP_VAR);
  reg = insn->ops[1].u.reg;
  gen_assert (reg > MAX_HARD_REG && reg != MIR_NON_VAR);
  loc = VARR_GET (MIR_reg_t, reg_renumber, reg);
  type = MIR_reg_type (ctx, reg - MAX_HARD_REG, curr_func_item->u.func);
  gen_assert (loc > MAX_HARD_REG);
  offset = target_get_stack_slot_offset (gen_ctx, type, loc - MAX_HARD_REG - 1);
  temp_hard_reg = get_reload_hreg (gen_ctx, MIR_NON_VAR, MIR_T_I64, FALSE);
  new_insn1 = MIR_new_insn (ctx, MIR_MOV, _MIR_new_var_op (ctx, temp_hard_reg),
                            MIR_new_int_op (ctx, offset + _MIR_addr_offset (ctx, insn->code)));
  new_insn2 = MIR_new_insn (ctx, MIR_ADD, _MIR_new_var_op (ctx, temp_hard_reg),
                            _MIR_new_var_op (ctx, temp_hard_reg), _MIR_new_var_op (ctx, base_reg));
  DEBUG (2, {
    bb_t bb = get_insn_bb (gen_ctx, insn);
    fprintf (debug_file, "    Adding before insn (in BB %lu) ", (unsigned long) bb->index);
    MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, FALSE);
    fprintf (debug_file, ":\n      ");
    MIR_output_insn (ctx, debug_file, new_insn1, curr_func_item->u.func, TRUE);
    fprintf (debug_file, "      ");
    MIR_output_insn (ctx, debug_file, new_insn2, curr_func_item->u.func, TRUE);
  });
  gen_add_insn_before (gen_ctx, insn, new_insn1);
  gen_add_insn_before (gen_ctx, insn, new_insn2);
  DEBUG (2, {
    fprintf (debug_file, "Changing ");
    MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, FALSE);
  });
  insn->code = MIR_MOV;
  insn->ops[1] = _MIR_new_var_op (ctx, temp_hard_reg);
  DEBUG (2, {
    fprintf (debug_file, " to ");
    MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
  });
}

static int rewrite_insn (gen_ctx_t gen_ctx, MIR_insn_t insn, MIR_reg_t base_reg,
                         struct rewrite_data *data) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_type_t type;
  size_t nops, i;
  MIR_op_t *op, mem_op;
#if !MIR_NO_GEN_DEBUG
  MIR_op_t in_op = MIR_new_int_op (ctx, 0),
           out_op = MIR_new_int_op (ctx, 0); /* To remove unitilized warning */
#endif
  MIR_op_mode_t data_mode;
  MIR_reg_t hard_reg, reg;
  int out_p, call_p, addr_reload_p, rld_in_num;
  int out_mem_op_num, in_mem_op_num, other_mem_op_num;
  nops = MIR_insn_nops (ctx, insn);
  out_mem_op_num = in_mem_op_num = -1;
  rld_in_num = 0;
  /* Update live info, save/restore regs living across calls, and check do we need addr reload:
   */
  for (int niter = 0; niter <= 1; niter++) {
    for (i = 0; i < nops; i++) {
      op = &insn->ops[i];
      data_mode = MIR_insn_op_mode (ctx, insn, i, &out_p);
      if (niter == 0 && (!out_p || op->mode == MIR_OP_VAR_MEM)) continue;
      if (niter == 1 && (out_p && op->mode != MIR_OP_VAR_MEM)) continue;
      switch (op->mode) {
      case MIR_OP_VAR:
        if (op->u.var <= MAX_HARD_REG) {
          bitmap_set_bit_p (func_used_hard_regs, op->u.var);
          if (data != NULL) update_live (op->u.var, out_p, data->live);
        } else {
          if (!out_p && VARR_GET (MIR_reg_t, reg_renumber, op->u.var) > MAX_HARD_REG
              && mode2type (data_mode) == MIR_T_I64)
            rld_in_num++;
          if (data != NULL) {
            update_live (op->u.var, out_p, data->live);
            if (bitmap_clear_bit_p (data->regs_to_save, op->u.var)) /* put (slot<-hr) after insn */
              spill_restore_reg (gen_ctx, op->u.var, base_reg, insn, TRUE, FALSE);
          }
        }
        break;
      case MIR_OP_VAR_MEM:
        if (op->u.var_mem.base <= MAX_HARD_REG)
          bitmap_set_bit_p (func_used_hard_regs, op->u.var_mem.base);
        if (op->u.var_mem.index <= MAX_HARD_REG)
          bitmap_set_bit_p (func_used_hard_regs, op->u.var_mem.index);
        if (op->u.var_mem.base != MIR_NON_VAR && op->u.var_mem.index != MIR_NON_VAR
            && op->u.var_mem.base > MAX_HARD_REG && op->u.var_mem.index > MAX_HARD_REG
            && VARR_GET (MIR_reg_t, reg_renumber, op->u.var_mem.base) > MAX_HARD_REG
            && VARR_GET (MIR_reg_t, reg_renumber, op->u.var_mem.index) > MAX_HARD_REG) {
          other_mem_op_num = -1;
          if (out_p) {
            gen_assert (out_mem_op_num < 0);
            out_mem_op_num = (int) i;
            if (in_mem_op_num >= 0) other_mem_op_num = in_mem_op_num;
          } else {
            gen_assert (in_mem_op_num < 0);
            in_mem_op_num = (int) i;
            if (out_mem_op_num >= 0) other_mem_op_num = out_mem_op_num;
          }
          if (other_mem_op_num < 0
              || op->u.var_mem.base != insn->ops[other_mem_op_num].u.var_mem.base
              || op->u.var_mem.index != insn->ops[other_mem_op_num].u.var_mem.index)
            rld_in_num += 2;
        }
        if (data != NULL) {
          if (op->u.var_mem.base != MIR_NON_VAR) {
            update_live (op->u.var_mem.base, FALSE, data->live);
            if (op->u.var_mem.base > MAX_HARD_REG) {
              if (bitmap_clear_bit_p (data->regs_to_save,
                                      op->u.var_mem.base)) /* put slot<-hr after */
                spill_restore_reg (gen_ctx, op->u.var_mem.base, base_reg, insn, TRUE, FALSE);
            }
          }
          if (op->u.var_mem.index != MIR_NON_VAR) {
            update_live (op->u.var_mem.index, FALSE, data->live);
            if (op->u.var_mem.index > MAX_HARD_REG) {
              if (bitmap_clear_bit_p (data->regs_to_save,
                                      op->u.var_mem.index)) /* put slot<-hr after */
                spill_restore_reg (gen_ctx, op->u.var_mem.index, base_reg, insn, TRUE, FALSE);
            }
          }
        }
        break;
      default: /* do nothing */ break;
      }
    }
    if (data != NULL && niter == 0) { /* right after processing outputs */
      MIR_reg_t early_clobbered_hard_reg1, early_clobbered_hard_reg2;
      target_get_early_clobbered_hard_regs (insn, &early_clobbered_hard_reg1,
                                            &early_clobbered_hard_reg2);
      if (early_clobbered_hard_reg1 != MIR_NON_VAR)
        update_live (early_clobbered_hard_reg1, TRUE, data->live);
      if (early_clobbered_hard_reg2 != MIR_NON_VAR)
        update_live (early_clobbered_hard_reg2, TRUE, data->live);
      if (MIR_call_code_p (insn->code)) {
        size_t nel;
        bb_insn_t bb_insn = insn->data;
        bitmap_iterator_t bi;
        FOREACH_BITMAP_BIT (bi, call_used_hard_regs[MIR_T_UNDEF], nel) {
          update_live ((MIR_reg_t) nel, TRUE, data->live);
        }
        FOREACH_BITMAP_BIT (bi, bb_insn->call_hard_reg_args, nel) {
          update_live ((MIR_reg_t) nel, FALSE, data->live);
        }
        FOREACH_BITMAP_BIT (bi, data->live, nel) {
          if (nel <= MAX_HARD_REG) continue;
          reg = (MIR_reg_t) nel;
          if (bitmap_bit_p (data->bb->spill_gen, reg)) continue; /* will be spilled in split */
          MIR_reg_t loc = VARR_GET (MIR_reg_t, reg_renumber, reg);
          if (loc > MAX_HARD_REG) continue;
          type = MIR_reg_type (gen_ctx->ctx, reg - MAX_HARD_REG, curr_func_item->u.func);
          int nregs = target_locs_num (loc, type);
          if (hreg_in_bitmap_p (loc, type, nregs, call_used_hard_regs[MIR_T_UNDEF])
              && bitmap_set_bit_p (data->regs_to_save, reg)) /* put (hr<-slot) after call */
            spill_restore_reg (gen_ctx, reg, base_reg, insn, TRUE, TRUE);
        }
      }
    }
  }
  addr_reload_p = rld_in_num > 2;
  out_reloads_num = in_reloads_num = 0;
  if (addr_reload_p) { /* not enough 2 temp int hard regs: address reload: */
    reload_addr (gen_ctx, insn, in_mem_op_num, out_mem_op_num, base_reg);
    get_reload_hreg (gen_ctx, MIR_NON_VAR, MIR_T_I64,
                     FALSE); /* reserve the 1st int temp hard reg */
  }
  if (MIR_addr_code_p (insn->code)) transform_addr (gen_ctx, insn, base_reg);
  call_p = MIR_call_code_p (insn->code);
  for (i = 0; i < nops; i++) {
    op = &insn->ops[i];
    data_mode = MIR_insn_op_mode (ctx, insn, i, &out_p);
    DEBUG (2, {
      if (out_p)
        out_op = *op; /* we don't care about multiple call outputs here */
      else
        in_op = *op;
    });
    switch (op->mode) {
    case MIR_OP_VAR:
      if (op->u.var <= MAX_HARD_REG) break;
      if (data_mode == MIR_OP_VAR) {
        gen_assert (insn->code == MIR_USE || (MIR_addr_code_p (insn->code) && i == 1));
        type = MIR_reg_type (ctx, op->u.var - MAX_HARD_REG, curr_func_item->u.func);
        data_mode = type == MIR_T_F    ? MIR_OP_FLOAT
                    : type == MIR_T_D  ? MIR_OP_DOUBLE
                    : type == MIR_T_LD ? MIR_OP_LDOUBLE
                                       : MIR_OP_INT;
      }
      MIR_reg_t loc = VARR_GET (MIR_reg_t, reg_renumber, op->u.var);
      if (!out_p && loc > MAX_HARD_REG && insn->code != MIR_USE && !MIR_addr_code_p (insn->code)
          && remat_const_reg_p (gen_ctx, op->u.var)) {
        /* Spilled constant: try folding the immediate right into the insn;
           otherwise change_reg rematerializes it into a reload hard reg. */
        MIR_op_t saved_op = *op;
        *op = MIR_new_int_op (ctx, (int64_t) VARR_GET (uint64_t, remat_vals, op->u.var));
        if (target_insn_ok_p (gen_ctx, insn)) break;
        *op = saved_op;
      }
      /* Spilled remat const def (`mov r, $imm`): drop the store.  Uses
         rematerialize; the slot is never read.  Turn into a noop move so
         the existing mov-to-self deletion removes it. */
      if (out_p && loc > MAX_HARD_REG && remat_const_reg_p (gen_ctx, op->u.var)
          && insn->code == MIR_MOV
          && (insn->ops[1].mode == MIR_OP_INT || insn->ops[1].mode == MIR_OP_UINT)) {
        insn->ops[0] = insn->ops[1] = _MIR_new_var_op (ctx, TEMP_INT_HARD_REG1);
        break;
      }
      if (!MIR_addr_code_p (insn->code) && i == 0 && loc > MAX_HARD_REG
          && try_spilled_reg_mem (gen_ctx, insn, (int) i, loc, base_reg))
        break;
      hard_reg = change_reg (gen_ctx, &mem_op, op->u.var, base_reg, data_mode, insn, out_p);
      if (hard_reg == MIR_NON_VAR) { /* we don't use hard regs for this type reg (e.g. ldouble) */
        *op = mem_op;
      } else {
        op->u.var = hard_reg;
      }
      break;
    case MIR_OP_VAR_MEM:
      if (call_p && MIR_blk_type_p (op->u.var_mem.type)) break;
      if (op->u.var_mem.base > MAX_HARD_REG && op->u.var_mem.base != MIR_NON_VAR) {
        op->u.var_mem.base
          = change_reg (gen_ctx, &mem_op, op->u.var_mem.base, base_reg, MIR_OP_INT, insn, FALSE);
        gen_assert (op->u.var_mem.base != MIR_NON_VAR); /* we can always use GP regs */
      }
      if (op->u.var_mem.index > MAX_HARD_REG && op->u.var_mem.index != MIR_NON_VAR) {
        op->u.var_mem.index
          = change_reg (gen_ctx, &mem_op, op->u.var_mem.index, base_reg, MIR_OP_INT, insn, FALSE);
        gen_assert (op->u.var_mem.index != MIR_NON_VAR); /* we can always use GP regs */
      }
      break;
    default: /* do nothing */ break;
    }
  }
  if (move_code_p (insn->code)) {
    if (MIR_op_eq_p (ctx, insn->ops[0], insn->ops[1])) {
      DEBUG (2, {
        fprintf (debug_file, "Deleting noop move ");
        MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, FALSE);
        fprintf (debug_file, " which was ");
        insn->ops[0] = out_op;
        insn->ops[1] = in_op;
        MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
      });
      bb_insn_t bb_insn;
      if (optimize_level > 0 && (bb_insn = insn->data) != NULL
          && DLIST_HEAD (bb_insn_t, bb_insn->bb->bb_insns) == bb_insn
          && DLIST_TAIL (bb_insn_t, bb_insn->bb->bb_insns) == bb_insn) { /* avoid empty bb */
        MIR_insn_t nop = MIR_new_insn_arr (gen_ctx->ctx, MIR_USE, 0, NULL);
        MIR_insert_insn_before (gen_ctx->ctx, curr_func_item, bb_insn->insn, nop);
        add_new_bb_insn (gen_ctx, nop, bb_insn->bb, FALSE);
      }
      gen_delete_insn (gen_ctx, insn);
      return 1;
    }
  }
  return 0;
}

static void rewrite (gen_ctx_t gen_ctx) {
  MIR_insn_t insn, next_insn, head_insn;
  MIR_reg_t base_reg = target_get_stack_slot_base_reg (gen_ctx);
  size_t insns_num = 0, movs_num = 0, deleted_movs_num = 0;
  bitmap_t global_hard_regs
    = _MIR_get_module_global_var_hard_regs (gen_ctx->ctx, curr_func_item->module);
  const int simplified_p = ONLY_SIMPLIFIED_RA || optimize_level < 2 || jmpi_p;

  if (simplified_p) {
    for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
         insn = next_insn) {
      next_insn = DLIST_NEXT (MIR_insn_t, insn);
      if (move_code_p (insn->code)) movs_num++;
      deleted_movs_num += rewrite_insn (gen_ctx, insn, base_reg, NULL);
      insns_num++;
    }
  } else {
    MIR_reg_t reg;
    bb_insn_t prev_bb_insn;
    bitmap_t live = temp_bitmap, regs_to_save = temp_bitmap2;
    bitmap_iterator_t bi;
    size_t nel;
    spill_cache_el_t spill_cache_el = {0, 0};
    spill_cache_age++;
    VARR_TRUNC (spill_cache_el_t, spill_cache, 0);
    while (VARR_LENGTH (spill_cache_el_t, spill_cache) <= curr_cfg->max_var)
      VARR_PUSH (spill_cache_el_t, spill_cache, spill_cache_el);
    for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
      struct rewrite_data data = {bb, live, regs_to_save};
      bitmap_copy (live, bb->live_out);
      bitmap_clear (regs_to_save);
      for (bb_insn_t bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns); bb_insn != NULL;
           bb_insn = prev_bb_insn) {
        prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
        insn = bb_insn->insn;
        if (move_code_p (insn->code)) movs_num++;
        deleted_movs_num += rewrite_insn (gen_ctx, insn, base_reg, &data);
        insns_num++;
      }
      gen_assert (bitmap_equal_p (live, bb->live_in));
      FOREACH_BITMAP_BIT (bi, regs_to_save, nel) {
        gen_assert (nel > MAX_HARD_REG);
        reg = (MIR_reg_t) nel;
        gen_assert (bitmap_bit_p (bb->spill_kill, reg));
        head_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns)->insn;
        spill_restore_reg (gen_ctx, reg, base_reg, head_insn, head_insn->code == MIR_LABEL, FALSE);
      }
    }
  }
  DEBUG (1, {
    fprintf (debug_file,
             "%5lu deleted RA noop moves out of %lu all moves (%.1f%%), out of %lu all insns "
             "(%.1f%%)\n",
             (unsigned long) deleted_movs_num, (unsigned long) movs_num,
             deleted_movs_num * 100.0 / movs_num, (unsigned long) insns_num,
             deleted_movs_num * 100.0 / insns_num);
  });
  if (global_hard_regs != NULL) /* we should not save/restore hard regs used by globals */
    bitmap_and_compl (func_used_hard_regs, func_used_hard_regs, global_hard_regs);
}

#if !MIR_NO_GEN_DEBUG
static void output_bb_spill_info (gen_ctx_t gen_ctx, bb_t bb) {
  output_bitmap (gen_ctx, "  live_in:", bb->live_in, TRUE, NULL);
  output_bitmap (gen_ctx, "  live_out:", bb->live_out, TRUE, NULL);
  output_bitmap (gen_ctx, "  spill_gen:", bb->spill_gen, TRUE, NULL);
  output_bitmap (gen_ctx, "  spill_kill:", bb->spill_kill, TRUE, NULL);
}
#endif

static void collect_spill_els (gen_ctx_t gen_ctx) {
  bb_t bb;
  edge_t e;
  size_t nel;
  bitmap_iterator_t bi;
  spill_el_t spill_el;

  VARR_TRUNC (spill_el_t, spill_els, 0); /* collect spill elements */
  for (bb = DLIST_EL (bb_t, curr_cfg->bbs, 2); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    /* we need non-empty BBs for splitting. we can not remove empty BB as a reg can be splitted
       around the BB and we need to generate spills/restores in this BB. */
    gen_assert (DLIST_HEAD (bb_insn_t, bb->bb_insns) != NULL);
    /* skip entry/exit bbs and split bbs */
    DEBUG (2, {
      fprintf (debug_file, " Process BB%lu(level %d) for splitting\n", (unsigned long) bb->index,
               bb_loop_level (bb));
    });
    /* Process out edges for spills: */
    spill_el.edge_p = spill_el.bb_end_p = TRUE;
    for (e = DLIST_TAIL (out_edge_t, bb->out_edges); e != NULL; e = DLIST_PREV (out_edge_t, e)) {
      bitmap_and_compl (temp_bitmap, e->dst->spill_gen, bb->spill_gen);
      if (bitmap_empty_p (temp_bitmap)) continue;
      FOREACH_BITMAP_BIT (bi, temp_bitmap, nel) {
        gen_assert (nel > MAX_HARD_REG);
        spill_el.reg = (MIR_reg_t) nel;
        spill_el.spill_p = TRUE;
        spill_el.u.e = e;
        VARR_PUSH (spill_el_t, spill_els, spill_el);
      }
    }
    /* Process input edges for restores: */
    for (e = DLIST_TAIL (in_edge_t, bb->in_edges); e != NULL; e = DLIST_PREV (in_edge_t, e)) {
      bitmap_clear (temp_bitmap);
      FOREACH_BITMAP_BIT (bi, e->src->spill_gen, nel) {
        if (bitmap_bit_p (bb->spill_gen, nel) || !bitmap_bit_p (bb->live_in, nel)) continue;
        bitmap_set_bit_p (temp_bitmap, nel);
      }
      if (bitmap_empty_p (temp_bitmap)) continue;
      FOREACH_BITMAP_BIT (bi, temp_bitmap, nel) {
        gen_assert (nel > MAX_HARD_REG);
        spill_el.reg = (MIR_reg_t) nel;
        spill_el.spill_p = FALSE;
        spill_el.u.e = e;
        VARR_PUSH (spill_el_t, spill_els, spill_el);
      }
    }
  }
}

#undef live_in
#undef live_out
#undef spill_gen
#undef spill_kill

static int spill_el_cmp (const spill_el_t *e1, const spill_el_t *e2) {
  if (e1->edge_p != e2->edge_p) return e1->edge_p - e2->edge_p; /* put bb first */
  if (e1->edge_p && e1->u.e != e2->u.e) return e1->u.e < e2->u.e ? -1 : 1;
  if (!e1->edge_p && e1->u.bb != e2->u.bb) return e1->u.bb->index < e2->u.bb->index ? -1 : 1;
  if (!e1->edge_p && e1->bb_end_p != e2->bb_end_p)
    return e1->bb_end_p - e2->bb_end_p; /* start first */
  if (e1->spill_p != e2->spill_p)       /* load first for bb start, store first otherwise: */
    return !e1->edge_p && !e1->bb_end_p ? e1->spill_p - e2->spill_p : e2->spill_p - e1->spill_p;
  return e1->reg == e2->reg ? 0 : e1->reg < e2->reg ? -1 : 1; /* smaller reg first */
}

static int spill_el_sort_cmp (const void *e1, const void *e2) { return spill_el_cmp (e1, e2); }

static void make_uniq_spill_els (gen_ctx_t gen_ctx) {
  size_t i, last, len = VARR_LENGTH (spill_el_t, spill_els);
  spill_el_t *els = VARR_ADDR (spill_el_t, spill_els);
  if (len == 0) return;
  for (last = 0, i = 1; i < len; i++) {
    if (spill_el_cmp (&els[last], &els[i]) == 0) continue;
    els[++last] = els[i];
  }
  VARR_TRUNC (spill_el_t, spill_els, last + 1);
}

#define at_start gen
#define at_end kill
#define at_src_p flag1
#define at_dst_p flag2
static void transform_edge_to_bb_placement (gen_ctx_t gen_ctx) {
  size_t i, j;
  MIR_insn_t insn;
  bb_t bb;
  edge_t e, e2, first_e;
  bitmap_t edge_regs = temp_bitmap;
  spill_el_t *spill_els_addr = VARR_ADDR (spill_el_t, spill_els);

  if (VARR_LENGTH (spill_el_t, spill_els) == 0) return;
  /* Initialize: */
  for (bb = DLIST_EL (bb_t, curr_cfg->bbs, 2); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bitmap_clear (bb->at_end);
    bitmap_clear (bb->at_start);
    for (e = DLIST_HEAD (out_edge_t, bb->out_edges); e != NULL; e = DLIST_NEXT (out_edge_t, e))
      e->at_src_p = e->at_dst_p = FALSE;
  }
  /* Setup common at_{start,end} and initial at_{src,dst}_p: */
  for (i = 0; i < VARR_LENGTH (spill_el_t, spill_els); i++) {
    gen_assert (spill_els_addr[i].edge_p);
    e = spill_els_addr[i].u.e;
    insn = DLIST_TAIL (bb_insn_t, e->src->bb_insns)->insn;
    /* remember restores sorted after spills: */
    e->at_src_p
      = spill_els_addr[i].spill_p || !MIR_any_branch_code_p (insn->code) || insn->code == MIR_JMP;
    e->at_dst_p = TRUE;
    bitmap_set_bit_p (e->src->at_end, spill_els_addr[i].reg);
    bitmap_set_bit_p (e->dst->at_start, spill_els_addr[i].reg);
  }
  /* Check edge spills/restores and with common one at src end and dst start and refine
     at_{src,dst}_p: */
  for (i = 0; i < VARR_LENGTH (spill_el_t, spill_els); i = j) {
    e = spill_els_addr[i].u.e;
    bitmap_clear (edge_regs);
    for (j = i; j < VARR_LENGTH (spill_el_t, spill_els) && e == spill_els_addr[j].u.e; j++)
      bitmap_set_bit_p (edge_regs, spill_els_addr[j].reg);
    if (e->at_src_p) {
      first_e = e2 = DLIST_HEAD (out_edge_t, e->src->out_edges);
      while (e2 != NULL && e2->at_src_p) e2 = DLIST_NEXT (out_edge_t, e2);
      if (e2 != NULL || !bitmap_equal_p (edge_regs, e->src->at_end))
        for (e2 = first_e; e2 != NULL; e2 = DLIST_NEXT (out_edge_t, e2)) e2->at_src_p = FALSE;
    }
    if (e->at_dst_p) {
      first_e = e2 = DLIST_HEAD (in_edge_t, e->dst->in_edges);
      while (e2 != NULL && e2->at_dst_p) e2 = DLIST_NEXT (in_edge_t, e2);
      if (e2 != NULL || !bitmap_equal_p (edge_regs, e->dst->at_start))
        for (e2 = first_e; e2 != NULL; e2 = DLIST_NEXT (in_edge_t, e2)) e2->at_dst_p = FALSE;
    }
  }
  for (size_t n = 0; n < VARR_LENGTH (spill_el_t, spill_els); n++) {
    e = spill_els_addr[n].u.e;
    if (!e->at_src_p || !e->at_dst_p) continue;
    if (DLIST_HEAD (out_edge_t, e->src->out_edges) == DLIST_TAIL (out_edge_t, e->src->out_edges))
      e->at_src_p = FALSE;
    else if (DLIST_HEAD (in_edge_t, e->dst->in_edges) == DLIST_TAIL (in_edge_t, e->dst->in_edges))
      e->at_dst_p = FALSE;
  }
  uint32_t start_split_bb_index = curr_bb_index;
  /* Changing to BB placement with splitting edges if necessary */
  for (size_t n = 0; n < VARR_LENGTH (spill_el_t, spill_els); n++) {
    gen_assert (spill_els_addr[n].edge_p);
    e = spill_els_addr[n].u.e;
    spill_els_addr[n].edge_p = FALSE;
    spill_els_addr[n].bb_end_p = FALSE;
    if (e->at_src_p) {
      spill_els_addr[n].u.bb = e->src;
      spill_els_addr[n].bb_end_p = TRUE;
    } else if (e->at_dst_p) {
      spill_els_addr[n].u.bb = e->dst;
    } else if (e->src->index >= start_split_bb_index) {  // ??? split_bb
      gen_assert (DLIST_LENGTH (out_edge_t, e->src->out_edges) == 1
                  && DLIST_LENGTH (in_edge_t, e->src->in_edges) == 1);
      spill_els_addr[n].u.bb = e->src;
    } else if (e->dst->index >= start_split_bb_index) {  // ?? split_bb
      gen_assert (DLIST_LENGTH (out_edge_t, e->dst->out_edges) == 1
                  && DLIST_LENGTH (in_edge_t, e->dst->in_edges) == 1);
      spill_els_addr[n].u.bb = e->dst;
    } else {
      /* put at split bb start, as we reuse existing edge to connect split bb, we will put
         next spill at the same split bb -- see processing order above */
      // ??? check reuse existing edge (start,end) in split_edge_if_necessary
      bb = split_edge_if_necessary (gen_ctx, e);
      spill_els_addr[n].u.bb = bb;
    }
  }
}

#undef at_start
#undef at_end
#undef at_src_p
#undef at_dst_p

static void split (gen_ctx_t gen_ctx) { /* split by putting spill/restore insns */
  int restore_p, after_p;
  bb_t bb;
  bb_insn_t bb_insn = NULL;
  MIR_reg_t reg, base_hreg = target_get_stack_slot_base_reg (gen_ctx);
  spill_el_t *spill_els_addr;

  collect_spill_els (gen_ctx);
  spill_els_addr = VARR_ADDR (spill_el_t, spill_els);
  qsort (spill_els_addr, VARR_LENGTH (spill_el_t, spill_els), sizeof (spill_el_t),
         spill_el_sort_cmp);
  DEBUG (2, {
    fprintf (debug_file, " Spills on edges:\n");
    for (size_t i = 0; i < VARR_LENGTH (spill_el_t, spill_els); i++) {
      gen_assert (spill_els_addr[i].edge_p);
      fprintf (debug_file, "  %s r%d on %s of edge bb%lu->bb%lu\n",
               spill_els_addr[i].spill_p ? "spill" : "restore", spill_els_addr[i].reg,
               spill_els_addr[i].bb_end_p ? "end" : "start",
               (unsigned long) spill_els_addr[i].u.e->src->index,
               (unsigned long) spill_els_addr[i].u.e->dst->index);
    }
  });
  transform_edge_to_bb_placement (gen_ctx);
  qsort (spill_els_addr, VARR_LENGTH (spill_el_t, spill_els), sizeof (spill_el_t),
         spill_el_sort_cmp);
  make_uniq_spill_els (gen_ctx);
  spill_els_addr = VARR_ADDR (spill_el_t, spill_els);
  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++MIR after splitting edges:\n");
    print_CFG (gen_ctx, TRUE, FALSE, TRUE, FALSE, NULL);
    fprintf (debug_file, "  Spills on BBs:\n");
    for (size_t i = 0; i < VARR_LENGTH (spill_el_t, spill_els); i++) {
      gen_assert (!spill_els_addr[i].edge_p);
      fprintf (debug_file, "    %s r%d on %s of bb%lu\n",
               spill_els_addr[i].spill_p ? "spill" : "restore", spill_els_addr[i].reg,
               spill_els_addr[i].bb_end_p ? "end" : "start",
               (unsigned long) spill_els_addr[i].u.bb->index);
    }
  });
  /* place spills and restores: */
  for (size_t i = 0; i < VARR_LENGTH (spill_el_t, spill_els); i++) { /* ??? debug info */
    bb = spill_els_addr[i].u.bb;
    reg = spill_els_addr[i].reg;
    gen_assert (reg > MAX_HARD_REG);
    restore_p = !spill_els_addr[i].spill_p;
    after_p = FALSE;
    if (spill_els_addr[i].bb_end_p) {
      bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns);
      if (!MIR_any_branch_code_p (bb_insn->insn->code)) after_p = TRUE;
    } else {
      bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns);
      if (bb_insn->insn->code == MIR_LABEL) after_p = TRUE;
    }
    spill_restore_reg (gen_ctx, reg, base_hreg, bb_insn->insn, after_p, restore_p);
  }
}

static void reg_alloc (gen_ctx_t gen_ctx) {
  MIR_reg_t reg, max_var = get_max_var (gen_ctx);
  const int simplified_p = ONLY_SIMPLIFIED_RA || optimize_level < 2 || jmpi_p;
  double _pt;

  _pt = real_usec_time ();
  build_live_ranges (gen_ctx);
  gen_profile_mark ("  RA.build_live_ranges", _pt);
  if (gen_profile_enabled ())
    fprintf (stderr, "  PROF   live_points=%d max_var=%u\n", curr_point, (unsigned) max_var);

  _pt = real_usec_time ();
  assign (gen_ctx);
  gen_profile_mark ("  RA.assign", _pt);
  collect_remat_consts (gen_ctx);
  if (gen_profile_enabled ())
    fprintf (stderr, "  PROF   stack_slots=%u\n", (unsigned) func_stack_slots_num);

  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++Disposition after assignment:");
    for (reg = MAX_HARD_REG + 1; reg <= max_var; reg++) {
      if ((reg - MAX_HARD_REG + 1) % 8 == 0) fprintf (debug_file, "\n");
      fprintf (debug_file, " %3u=>", reg);
      if (VARR_LENGTH (live_range_t, var_live_ranges) <= reg
          || VARR_GET (live_range_t, var_live_ranges, reg) == NULL)
        fprintf (debug_file, "UA");
      else
        fprintf (debug_file, "%-2u", VARR_GET (MIR_reg_t, reg_renumber, reg));
    }
    fprintf (debug_file, "\n");
  });
  _pt = real_usec_time ();
  rewrite (gen_ctx); /* After rewrite the BB live info is invalid as it is used for spill info */
  gen_profile_mark ("  RA.rewrite", _pt);
  if (!simplified_p) {
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++Spill info:\n");
      print_CFG (gen_ctx, TRUE, FALSE, FALSE, FALSE, output_bb_spill_info);
    });
    _pt = real_usec_time ();
    split (gen_ctx);
    gen_profile_mark ("  RA.split", _pt);
  }
  free_func_live_ranges (gen_ctx);
}

static void init_ra (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  gen_ctx->ra_ctx = gen_malloc (gen_ctx, sizeof (struct ra_ctx));
  VARR_CREATE (MIR_reg_t, reg_renumber, alloc, 0);
  VARR_CREATE (allocno_info_t, sorted_regs, alloc, 0);
  VARR_CREATE (bitmap_t, used_locs, alloc, 0);
  VARR_CREATE (bitmap_t, busy_used_locs, alloc, 0);
  VARR_CREATE (bitmap_t, var_bbs, alloc, 0);
  VARR_CREATE (lr_gap_t, spill_gaps, alloc, 0);
  VARR_CREATE (lr_gap_t, curr_gaps, alloc, 0);
  VARR_CREATE (bitmap_t, lr_all_unions, alloc, 0);
  VARR_CREATE (bitmap_t, lr_busy_unions, alloc, 0);
  VARR_CREATE (spill_el_t, spill_els, alloc, 0);
  init_lr_gap_tab (gen_ctx);
  VARR_CREATE (spill_cache_el_t, spill_cache, alloc, 0);
  spill_cache_age = 0;
  conflict_locs1 = bitmap_create2 (alloc, 3 * MAX_HARD_REG / 2);
  remat_const_regs = remat_killed = NULL;
  VARR_CREATE (uint64_t, remat_vals, alloc, 0);
}

static void finish_ra (gen_ctx_t gen_ctx) {
  VARR_DESTROY (MIR_reg_t, reg_renumber);
  VARR_DESTROY (allocno_info_t, sorted_regs);
  while (VARR_LENGTH (bitmap_t, used_locs) != 0) bitmap_destroy (VARR_POP (bitmap_t, used_locs));
  VARR_DESTROY (bitmap_t, used_locs);
  while (VARR_LENGTH (bitmap_t, busy_used_locs) != 0)
    bitmap_destroy (VARR_POP (bitmap_t, busy_used_locs));
  VARR_DESTROY (bitmap_t, busy_used_locs);
  while (VARR_LENGTH (bitmap_t, var_bbs) != 0) bitmap_destroy (VARR_POP (bitmap_t, var_bbs));
  VARR_DESTROY (bitmap_t, var_bbs);
  VARR_DESTROY (lr_gap_t, spill_gaps);
  VARR_DESTROY (lr_gap_t, curr_gaps);
  while (VARR_LENGTH (bitmap_t, lr_all_unions) != 0)
    bitmap_destroy (VARR_POP (bitmap_t, lr_all_unions));
  VARR_DESTROY (bitmap_t, lr_all_unions);
  while (VARR_LENGTH (bitmap_t, lr_busy_unions) != 0)
    bitmap_destroy (VARR_POP (bitmap_t, lr_busy_unions));
  VARR_DESTROY (bitmap_t, lr_busy_unions);
  VARR_DESTROY (spill_el_t, spill_els);
  finish_lr_gap_tab (gen_ctx);
  VARR_DESTROY (spill_cache_el_t, spill_cache);
  bitmap_destroy (conflict_locs1);
  VARR_DESTROY (uint64_t, remat_vals);
  gen_free (gen_ctx, gen_ctx->ra_ctx);
  gen_ctx->ra_ctx = NULL;
}

/* New Page */

/* Insn combining after RA requires dead notes and is done in forward insn processing.
   It is done for the following cases:
     o splitting insns: lr restore (r = mem) ; bcmp r => bcmp mem
     o meeting 2-op constraints after RA (when p2 and p0 got hr0):
       p1=mem; add p2,p0,p1(dead p1) => hr1=mem; add hr0,hr0,hr1 => add hr0,mem */

struct var_ref { /* We keep track of the last reg ref in this struct. */
  MIR_insn_t insn;
  size_t insn_num;
  size_t nop;
  char def_p, del_p; /* def/use and deleted */
};

typedef struct var_ref var_ref_t;

DEF_VARR (var_ref_t);

struct combine_ctx {
  VARR (size_t) * var_ref_ages;
  VARR (var_ref_t) * var_refs;
  var_ref_t *var_refs_addr;
  size_t *var_ref_ages_addr;
  size_t curr_bb_var_ref_age;
  size_t last_mem_ref_insn_num;
  VARR (MIR_reg_t) * insn_vars; /* registers considered for substitution */
  VARR (size_t) * changed_op_numbers;
  VARR (MIR_op_t) * last_right_ops;
  bitmap_t vars_bitmap;
};

#define var_ref_ages gen_ctx->combine_ctx->var_ref_ages
#define var_refs gen_ctx->combine_ctx->var_refs
#define var_refs_addr gen_ctx->combine_ctx->var_refs_addr
#define var_ref_ages_addr gen_ctx->combine_ctx->var_ref_ages_addr
#define curr_bb_var_ref_age gen_ctx->combine_ctx->curr_bb_var_ref_age
#define last_mem_ref_insn_num gen_ctx->combine_ctx->last_mem_ref_insn_num
#define insn_vars gen_ctx->combine_ctx->insn_vars
#define changed_op_numbers gen_ctx->combine_ctx->changed_op_numbers
#define last_right_ops gen_ctx->combine_ctx->last_right_ops
#define vars_bitmap gen_ctx->combine_ctx->vars_bitmap

static MIR_insn_code_t commutative_insn_code (MIR_insn_code_t insn_code) {
  switch (insn_code) {
    /* we can not change fp comparison and branches because NaNs */
  case MIR_ADD:
  case MIR_ADDS:
  case MIR_FADD:
  case MIR_DADD:
  case MIR_LDADD:
  case MIR_MUL:
  case MIR_MULS:
  case MIR_MULO:
  case MIR_MULOS:
  case MIR_UMULO:
  case MIR_UMULOS:
  case MIR_FMUL:
  case MIR_DMUL:
  case MIR_LDMUL:
  case MIR_AND:
  case MIR_OR:
  case MIR_XOR:
  case MIR_ANDS:
  case MIR_ORS:
  case MIR_XORS:
  case MIR_EQ:
  case MIR_EQS:
  case MIR_FEQ:
  case MIR_DEQ:
  case MIR_LDEQ:
  case MIR_NE:
  case MIR_NES:
  case MIR_FNE:
  case MIR_DNE:
  case MIR_LDNE:
  case MIR_BEQ:
  case MIR_BEQS:
  case MIR_FBEQ:
  case MIR_DBEQ:
  case MIR_LDBEQ:
  case MIR_BNE:
  case MIR_BNES:
  case MIR_FBNE:
  case MIR_DBNE:
  case MIR_LDBNE: return insn_code; break;
  case MIR_LT: return MIR_GT;
  case MIR_LTS: return MIR_GTS;
  case MIR_ULT: return MIR_UGT;
  case MIR_ULTS: return MIR_UGTS;
  case MIR_LE: return MIR_GE;
  case MIR_LES: return MIR_GES;
  case MIR_ULE: return MIR_UGE;
  case MIR_ULES: return MIR_UGES;
  case MIR_GT: return MIR_LT;
  case MIR_GTS: return MIR_LTS;
  case MIR_UGT: return MIR_ULT;
  case MIR_UGTS: return MIR_ULTS;
  case MIR_GE: return MIR_LE;
  case MIR_GES: return MIR_LES;
  case MIR_UGE: return MIR_ULE;
  case MIR_UGES: return MIR_ULES;
  case MIR_BLT: return MIR_BGT;
  case MIR_BLTS: return MIR_BGTS;
  case MIR_UBLT: return MIR_UBGT;
  case MIR_UBLTS: return MIR_UBGTS;
  case MIR_BLE: return MIR_BGE;
  case MIR_BLES: return MIR_BGES;
  case MIR_UBLE: return MIR_UBGE;
  case MIR_UBLES: return MIR_UBGES;
  case MIR_BGT: return MIR_BLT;
  case MIR_BGTS: return MIR_BLTS;
  case MIR_UBGT: return MIR_UBLT;
  case MIR_UBGTS: return MIR_UBLTS;
  case MIR_BGE: return MIR_BLE;
  case MIR_BGES: return MIR_BLES;
  case MIR_UBGE: return MIR_UBLE;
  case MIR_UBGES: return MIR_UBLES;
  default: return MIR_INSN_BOUND;
  }
}

static int obsolete_var_p (gen_ctx_t gen_ctx, MIR_reg_t var, size_t def_insn_num) {
  return (var < VARR_LENGTH (size_t, var_ref_ages) && var_ref_ages_addr[var] == curr_bb_var_ref_age
          && var_refs_addr[var].insn_num > def_insn_num);
}

static int obsolete_var_op_p (gen_ctx_t gen_ctx, MIR_op_t op, size_t def_insn_num) {
  return op.mode == MIR_OP_VAR && obsolete_var_p (gen_ctx, op.u.var, def_insn_num);
}

static int obsolete_op_p (gen_ctx_t gen_ctx, MIR_op_t op, size_t def_insn_num) {
  if (obsolete_var_op_p (gen_ctx, op, def_insn_num)) return TRUE;
  if (op.mode != MIR_OP_VAR_MEM) return FALSE;
  if (op.u.var_mem.base != MIR_NON_VAR && obsolete_var_p (gen_ctx, op.u.var_mem.base, def_insn_num))
    return TRUE;
  if (op.u.var_mem.index != MIR_NON_VAR
      && obsolete_var_p (gen_ctx, op.u.var_mem.index, def_insn_num))
    return TRUE;
  return last_mem_ref_insn_num > def_insn_num;
}

static int safe_var_substitution_p (gen_ctx_t gen_ctx, MIR_reg_t var, bb_insn_t bb_insn) {
  return (var != MIR_NON_VAR && var < VARR_LENGTH (size_t, var_ref_ages)
          && var_ref_ages_addr[var] == curr_bb_var_ref_age
          && var_refs_addr[var].def_p
          /* It is not safe to substitute if there is another use after def insn before
             the current insn as we delete def insn after the substitution. */
          && find_bb_insn_dead_var (bb_insn, var) != NULL);
}

static void combine_process_var (gen_ctx_t gen_ctx, MIR_reg_t var, bb_insn_t bb_insn) {
  if (!safe_var_substitution_p (gen_ctx, var, bb_insn) || !bitmap_set_bit_p (vars_bitmap, var))
    return;
  VARR_PUSH (MIR_reg_t, insn_vars, var);
}

static void combine_process_op (gen_ctx_t gen_ctx, const MIR_op_t *op_ref, bb_insn_t bb_insn) {
  if (op_ref->mode == MIR_OP_VAR) {
    combine_process_var (gen_ctx, op_ref->u.var, bb_insn);
  } else if (op_ref->mode == MIR_OP_VAR_MEM) {
    if (op_ref->u.var_mem.base != MIR_NON_VAR)
      combine_process_var (gen_ctx, op_ref->u.var_mem.base, bb_insn);
    if (op_ref->u.var_mem.index != MIR_NON_VAR)
      combine_process_var (gen_ctx, op_ref->u.var_mem.index, bb_insn);
  }
}

static int hard_reg_used_in_bb_insn_p (gen_ctx_t gen_ctx, bb_insn_t bb_insn, MIR_reg_t var) {
  int op_num;
  MIR_reg_t v;
  insn_var_iterator_t iter;

  FOREACH_IN_INSN_VAR (gen_ctx, iter, bb_insn->insn, v, op_num) {
    if (v == var) return TRUE;
  }
  return FALSE;
}

static int combine_delete_insn (gen_ctx_t gen_ctx, MIR_insn_t def_insn, bb_insn_t bb_insn) {
  MIR_reg_t var;

  gen_assert (def_insn->ops[0].mode == MIR_OP_VAR);
  var = def_insn->ops[0].u.var;
  if (var_ref_ages_addr[var] != curr_bb_var_ref_age || var_refs_addr[var].del_p) return FALSE;
  DEBUG (2, {
    fprintf (debug_file, "      deleting now dead insn ");
    print_bb_insn (gen_ctx, def_insn->data, TRUE);
  });
  remove_bb_insn_dead_var (gen_ctx, bb_insn, var);
  move_bb_insn_dead_vars (gen_ctx, bb_insn, def_insn->data, hard_reg_used_in_bb_insn_p);
  /* We should delete the def insn here because of possible substitution of the def
     insn 'r0 = ... r0 ...'.  We still need valid entry for def here to find obsolete
     definiton, e.g. "r1 = r0; r0 = ...; r0 = ... (deleted); ...= ...r1..." */
  gen_delete_insn (gen_ctx, def_insn);
  var_refs_addr[var].del_p = TRUE; /* to exclude repetitive deletion */
  return TRUE;
}

static MIR_UNUSED int64_t power2 (int64_t p) {
  int64_t n = 1;

  if (p < 0) return 0;
  while (p-- > 0) n *= 2;
  return n;
}

static MIR_insn_t get_uptodate_def_insn (gen_ctx_t gen_ctx, int var) {
  MIR_insn_t def_insn;

  if (!var_refs_addr[var].def_p) return NULL;
  gen_assert (!var_refs_addr[var].del_p);
  def_insn = var_refs_addr[var].insn;
  /* Checking r0 = ... r1 ...; ...; r1 = ...; ...; insn */
  if ((def_insn->nops > 1 && obsolete_op_p (gen_ctx, def_insn->ops[1], var_refs_addr[var].insn_num))
      || (def_insn->nops > 2
          && obsolete_op_p (gen_ctx, def_insn->ops[2], var_refs_addr[var].insn_num)))
    return NULL;
  return def_insn;
}

static int combine_substitute (gen_ctx_t gen_ctx, bb_insn_t *bb_insn_ref, long *deleted_insns_num) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_insn_t bb_insn = *bb_insn_ref;
  MIR_insn_t insn = bb_insn->insn, def_insn;
  size_t i, nops = insn->nops;
  int out_p, insn_change_p, insn_var_change_p, op_change_p, success_p;
  MIR_op_t *op_ref, saved_op;
  MIR_reg_t var, early_clobbered_hard_reg1, early_clobbered_hard_reg2;

  if (nops == 0) return FALSE;
  VARR_TRUNC (MIR_op_t, last_right_ops, 0);
  for (i = 0; i < nops; i++) VARR_PUSH (MIR_op_t, last_right_ops, insn->ops[i]);
  VARR_TRUNC (MIR_reg_t, insn_vars, 0);
  bitmap_clear (vars_bitmap);
  for (i = 0; i < nops; i++) {
    MIR_insn_op_mode (ctx, insn, i, &out_p);
    if (out_p || insn->ops[i].mode == MIR_OP_VAR_MEM) continue;
    combine_process_op (gen_ctx, &insn->ops[i], bb_insn);
  }

  if (move_code_p (insn->code) && insn->ops[1].mode == MIR_OP_VAR
      && VARR_LENGTH (MIR_reg_t, insn_vars) != 0
      && VARR_LAST (MIR_reg_t, insn_vars) == insn->ops[1].u.var) {
    /* We can change move src.  Try to change insn the following way:
       r0 = r2 op r3; ...; ... = r0  =>  ...; ... = r2 op r3 */
    var = insn->ops[1].u.var;
    if ((def_insn = get_uptodate_def_insn (gen_ctx, var)) == NULL
        || MIR_call_code_p (def_insn->code))
      return FALSE;
    target_get_early_clobbered_hard_regs (def_insn, &early_clobbered_hard_reg1,
                                          &early_clobbered_hard_reg2);
    if (!move_code_p (def_insn->code) && early_clobbered_hard_reg1 == MIR_NON_VAR
        && early_clobbered_hard_reg2 == MIR_NON_VAR && insn->ops[1].mode == MIR_OP_VAR
        && insn->ops[1].u.var == var
        /* Check that insn->ops[0] is not mem[...hr0...]: */
        && (insn->ops[0].mode != MIR_OP_VAR_MEM
            || (insn->ops[0].u.var_mem.base != var && insn->ops[0].u.var_mem.index != var))) {
      saved_op = def_insn->ops[0];
      def_insn->ops[0] = insn->ops[0];
      success_p = target_insn_ok_p (gen_ctx, def_insn);
      def_insn->ops[0] = saved_op;
      if (!success_p) return FALSE;
      gen_move_insn_before (gen_ctx, insn, def_insn);
      DEBUG (2, {
        fprintf (debug_file, "      moving insn ");
        print_bb_insn (gen_ctx, def_insn->data, FALSE);
        fprintf (debug_file, "      before insn ");
        print_bb_insn (gen_ctx, bb_insn, TRUE);
      });
      def_insn->ops[0] = insn->ops[0];
      DEBUG (2, {
        fprintf (debug_file, "      changing it to ");
        print_bb_insn (gen_ctx, def_insn->data, TRUE);
        fprintf (debug_file, "      deleting insn ");
        print_bb_insn (gen_ctx, bb_insn, TRUE);
      });
      gen_delete_insn (gen_ctx, insn);
      (*deleted_insns_num)++;
      *bb_insn_ref = def_insn->data;
      return TRUE;
    }
  }
  insn_change_p = FALSE;
  success_p = TRUE;
  while (VARR_LENGTH (MIR_reg_t, insn_vars) != 0) {
    var = VARR_POP (MIR_reg_t, insn_vars);
    if ((def_insn = get_uptodate_def_insn (gen_ctx, var)) == NULL) continue;
    if (!move_code_p (def_insn->code)) continue;
    insn_var_change_p = FALSE;
    for (i = 0; i < nops; i++) { /* Change all var occurences: */
      op_ref = &insn->ops[i];
      op_change_p = FALSE;
      MIR_insn_op_mode (ctx, insn, i, &out_p);
      if (!out_p && op_ref->mode == MIR_OP_VAR && op_ref->u.var == var) {
        /* It is not safe to substitute if there is another use after def insn before
           the current as we delete def insn after substitution. */
        *op_ref = def_insn->ops[1];
        insn_var_change_p = op_change_p = TRUE;
      } else if (op_ref->mode == MIR_OP_VAR_MEM
                 && (op_ref->u.var_mem.base == var || op_ref->u.var_mem.index == var)) {
        if (def_insn->ops[1].mode != MIR_OP_VAR) {
          success_p = FALSE;
        } else {
          if (op_ref->u.var_mem.base == var) op_ref->u.var_mem.base = def_insn->ops[1].u.var;
          if (op_ref->u.var_mem.index == var) op_ref->u.var_mem.index = def_insn->ops[1].u.var;
          insn_var_change_p = op_change_p = TRUE;
        }
      }
      if (op_change_p) VARR_PUSH (size_t, changed_op_numbers, i);
    }
    if (insn_var_change_p) {
      if (success_p) success_p = i >= nops && target_insn_ok_p (gen_ctx, insn);
      if (success_p) insn_change_p = TRUE;
      while (VARR_LENGTH (size_t, changed_op_numbers)) {
        i = VARR_POP (size_t, changed_op_numbers);
        if (success_p)
          VARR_SET (MIR_op_t, last_right_ops, i, insn->ops[i]);
        else
          insn->ops[i] = VARR_GET (MIR_op_t, last_right_ops, i); /* restore changed operands */
      }
      if (success_p) {
        gen_assert (def_insn != NULL);
        if (combine_delete_insn (gen_ctx, def_insn, bb_insn)) (*deleted_insns_num)++;
        DEBUG (2, {
          fprintf (debug_file, "      changing to ");
          print_bb_insn (gen_ctx, bb_insn, TRUE);
        });
      }
    }
  }
  return insn_change_p;
}

static MIR_insn_t combine_exts (gen_ctx_t gen_ctx, bb_insn_t bb_insn, long *deleted_insns_num) {
  MIR_insn_t def_insn, insn = bb_insn->insn;
  MIR_insn_code_t code = insn->code;
  MIR_op_t *op, saved_op;
  int w, w2, sign_p = FALSE, sign2_p = FALSE, ok_p;

  if ((w = get_ext_params (code, &sign_p)) == 0) return NULL;
  op = &insn->ops[1];
  if (op->mode != MIR_OP_VAR || !safe_var_substitution_p (gen_ctx, op->u.var, bb_insn)) return NULL;
  def_insn = var_refs_addr[op->u.var].insn;
  if ((w2 = get_ext_params (def_insn->code, &sign2_p)) == 0) return NULL;
  if (obsolete_op_p (gen_ctx, def_insn->ops[1], var_refs_addr[op->u.var].insn_num)) return NULL;
  if (w <= w2) {
    /* [u]ext<w2> b,a; ... [u]ext<w> c,b -> [u]ext<w> c,a when <w> <= <w2>: */
    saved_op = insn->ops[1];
    insn->ops[1] = def_insn->ops[1];
    if (!target_insn_ok_p (gen_ctx, insn)) {
      insn->ops[1] = saved_op;
      return NULL;
    }
    DEBUG (2, {
      fprintf (debug_file, "      changing to ");
      print_bb_insn (gen_ctx, bb_insn, TRUE);
    });
    if (combine_delete_insn (gen_ctx, def_insn, bb_insn)) (*deleted_insns_num)++;
    return insn;
  } else if (w2 < w && (sign_p || !sign2_p)) { /* exclude ext<w2>, uext<w> pair */
    /* [u]ext<w2> b,a; .. [u]ext<w> c,b -> [[u]ext<w2> b,a;] .. [u]ext<w2> c,a */
    saved_op = insn->ops[1];
    insn->ops[1] = def_insn->ops[1];
    insn->code = def_insn->code;
    ok_p = target_insn_ok_p (gen_ctx, insn);
    insn->ops[1] = saved_op;
    insn->code = code;
    if (!ok_p) return NULL;
    DEBUG (2, {
      fprintf (debug_file, "      changing ");
      print_bb_insn (gen_ctx, bb_insn, FALSE);
    });
    insn->ops[1] = def_insn->ops[1];
    insn->code = def_insn->code;
    DEBUG (2, {
      fprintf (debug_file, " to ");
      print_bb_insn (gen_ctx, bb_insn, TRUE);
    });
    if (combine_delete_insn (gen_ctx, def_insn, bb_insn)) (*deleted_insns_num)++;
    return insn;
  }
  return NULL;
}

static void setup_var_ref (gen_ctx_t gen_ctx, MIR_reg_t var, MIR_insn_t insn, size_t nop,
                           size_t insn_num, int def_p) {
  static const var_ref_t var_ref = {NULL, 0, 0, FALSE, FALSE};

  if (var == MIR_NON_VAR) return;
  gen_assert (VARR_LENGTH (var_ref_t, var_refs) == VARR_LENGTH (size_t, var_ref_ages));
  if (VARR_LENGTH (var_ref_t, var_refs) <= var) {
    do {
      VARR_PUSH (size_t, var_ref_ages, 0);
      VARR_PUSH (var_ref_t, var_refs, var_ref);
    } while (VARR_LENGTH (var_ref_t, var_refs) <= var);
    var_refs_addr = VARR_ADDR (var_ref_t, var_refs);
    var_ref_ages_addr = VARR_ADDR (size_t, var_ref_ages);
  }
  var_ref_ages_addr[var] = curr_bb_var_ref_age;
  var_refs_addr[var].insn = insn;
  var_refs_addr[var].nop = nop;
  var_refs_addr[var].insn_num = insn_num;
  var_refs_addr[var].def_p = def_p;
  var_refs_addr[var].del_p = FALSE;
}

static void remove_property_insn (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  gen_assert (insn->code == MIR_PRSET || insn->code == MIR_PRBEQ || insn->code == MIR_PRBNE);
  if (insn->code == MIR_PRSET
      || (insn->code == MIR_PRBEQ && (insn->ops[2].mode != MIR_OP_INT || insn->ops[2].u.i != 0))
      || (insn->code == MIR_PRBNE && (insn->ops[2].mode != MIR_OP_INT || insn->ops[2].u.i == 0))) {
    DEBUG (2, {
      fprintf (debug_file, "      removing ");
      print_insn (gen_ctx, insn, TRUE);
    });
    gen_delete_insn (gen_ctx, insn);
  } else { /* make unconditional jump */
    MIR_context_t ctx = gen_ctx->ctx;
    MIR_insn_t new_insn = MIR_new_insn (ctx, MIR_JMP, insn->ops[0]);
    MIR_insert_insn_before (ctx, curr_func_item, insn, new_insn);
    DEBUG (2, {
      fprintf (debug_file, "      changing ");
      print_insn (gen_ctx, insn, FALSE);
    });
    new_insn->data = insn->data;
    if (optimize_level > 0) {
      bb_insn_t bb_insn = insn->data;
      bb_insn->insn = new_insn;
    }
    MIR_remove_insn (ctx, curr_func_item, insn);
    DEBUG (2, {
      fprintf (debug_file, " to ");
      print_insn (gen_ctx, new_insn, TRUE);
    });
  }
}

static void combine (gen_ctx_t gen_ctx, int no_property_p) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_code_t code, new_code;
  MIR_insn_t insn, new_insn;
  bb_insn_t bb_insn, next_bb_insn;
  size_t iter, nops, i, curr_insn_num;
  MIR_op_t temp_op, *op_ref;
  MIR_reg_t early_clobbered_hard_reg1, early_clobbered_hard_reg2;
  int out_p, change_p, block_change_p, label_only_p;
  long insns_num = 0, deleted_insns_num = 0;

  gen_assert (optimize_level > 0);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    do {
      DEBUG (2, { fprintf (debug_file, "Processing bb%lu\n", (unsigned long) bb->index); });
      block_change_p = FALSE;
      curr_bb_var_ref_age++;
      last_mem_ref_insn_num = 0; /* means undef */
      label_only_p = TRUE;
      for (bb_insn = DLIST_HEAD (bb_insn_t, bb->bb_insns), curr_insn_num = 1; bb_insn != NULL;
           bb_insn = next_bb_insn, curr_insn_num++) {
        next_bb_insn = DLIST_NEXT (bb_insn_t, bb_insn);
        insn = bb_insn->insn;
        nops = MIR_insn_nops (ctx, insn);
        if (insn->code == MIR_LABEL) {
          if (!label_only_p) {
            /* We can move insns with temp hard regs inside BB. It
               is important to remove labels inside BB as we use labels to find BBs for lazy BB
               generation and temp regs can be used between BBs in this generation mode. */
            DEBUG (2, {
              fprintf (debug_file, "  Remove label inside BB ");
              print_bb_insn (gen_ctx, bb_insn, TRUE);
            });
            gen_delete_insn (gen_ctx, insn);
          }
          continue;
        }
        label_only_p = FALSE;
        insns_num++;
        DEBUG (2, {
          fprintf (debug_file, "  Processing ");
          print_bb_insn (gen_ctx, bb_insn, TRUE);
        });
        if (insn->code == MIR_PRSET || insn->code == MIR_PRBEQ || insn->code == MIR_PRBNE) {
          if (no_property_p) remove_property_insn (gen_ctx, insn);
          continue;
        }
        target_get_early_clobbered_hard_regs (insn, &early_clobbered_hard_reg1,
                                              &early_clobbered_hard_reg2);
        if (early_clobbered_hard_reg1 != MIR_NON_VAR)
          setup_var_ref (gen_ctx, early_clobbered_hard_reg1, insn, 0 /* whatever */, curr_insn_num,
                         TRUE);
        if (early_clobbered_hard_reg2 != MIR_NON_VAR)
          setup_var_ref (gen_ctx, early_clobbered_hard_reg2, insn, 0 /* whatever */, curr_insn_num,
                         TRUE);
        if (MIR_call_code_p (code = insn->code)) {
          for (size_t hr = 0; hr <= MAX_HARD_REG; hr++)
            if (bitmap_bit_p (call_used_hard_regs[MIR_T_UNDEF], hr)) {
              setup_var_ref (gen_ctx, (MIR_reg_t) hr, insn, 0 /* whatever */, curr_insn_num, TRUE);
            }
          last_mem_ref_insn_num = curr_insn_num; /* Potentially call can change memory */
        } else if (code == MIR_VA_BLOCK_ARG) {
          last_mem_ref_insn_num = curr_insn_num; /* Change memory */
        } else if (code == MIR_RET) {
          /* ret is transformed in machinize and should be not modified after that */
        } else if ((new_insn = combine_exts (gen_ctx, bb_insn, &deleted_insns_num)) != NULL) {
          /* ssa ext removal is not enough as we can add ext insn in machinize for args and rets
           */
          bb_insn = new_insn->data;
          insn = new_insn;
          nops = MIR_insn_nops (ctx, insn);
          block_change_p = TRUE;
        } else {
          if ((change_p = combine_substitute (gen_ctx, &bb_insn, &deleted_insns_num))) {
            insn = bb_insn->insn;
            nops = MIR_insn_nops (ctx, insn);
          } else if (!change_p
                     && (new_code = commutative_insn_code (insn->code)) != MIR_INSN_BOUND) {
            insn->code = new_code;
            temp_op = insn->ops[1];
            insn->ops[1] = insn->ops[2];
            insn->ops[2] = temp_op;
            if (combine_substitute (gen_ctx, &bb_insn, &deleted_insns_num)) {
              insn = bb_insn->insn;
              nops = MIR_insn_nops (ctx, insn);
              change_p = TRUE;
            } else {
              insn->code = code;
              temp_op = insn->ops[1];
              insn->ops[1] = insn->ops[2];
              insn->ops[2] = temp_op;
            }
          }
          if (change_p) block_change_p = TRUE;
          if (code == MIR_BSTART || code == MIR_BEND) last_mem_ref_insn_num = curr_insn_num;
        }

        for (iter = 0; iter < 2; iter++) { /* update var ref info: */
          for (i = 0; i < nops; i++) {
            op_ref = &insn->ops[i];
            MIR_insn_op_mode (ctx, insn, i, &out_p);
            if (op_ref->mode == MIR_OP_VAR && !iter == !out_p) {
              /* process in ops on 0th iteration and out ops on 1th iteration */
              setup_var_ref (gen_ctx, op_ref->u.var, insn, i, curr_insn_num, iter == 1);
            } else if (op_ref->mode == MIR_OP_VAR_MEM) {
              if (out_p && iter == 1)
                last_mem_ref_insn_num = curr_insn_num;
              else if (iter == 0) {
                setup_var_ref (gen_ctx, op_ref->u.var_mem.base, insn, i, curr_insn_num, FALSE);
                setup_var_ref (gen_ctx, op_ref->u.var_mem.index, insn, i, curr_insn_num, FALSE);
              }
            }
          }
        }
      }
    } while (block_change_p);
  }
  DEBUG (1, {
    fprintf (debug_file, "%5ld deleted combine insns out of %ld (%.1f%%)\n", deleted_insns_num,
             insns_num, 100.0 * deleted_insns_num / insns_num);
  });
}

static void init_combine (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  gen_ctx->combine_ctx = gen_malloc (gen_ctx, sizeof (struct combine_ctx));
  curr_bb_var_ref_age = 0;
  VARR_CREATE (size_t, var_ref_ages, alloc, 0);
  VARR_CREATE (var_ref_t, var_refs, alloc, 0);
  VARR_CREATE (MIR_reg_t, insn_vars, alloc, 0);
  VARR_CREATE (size_t, changed_op_numbers, alloc, 16);
  VARR_CREATE (MIR_op_t, last_right_ops, alloc, 16);
  vars_bitmap = bitmap_create (alloc);
}

static void finish_combine (gen_ctx_t gen_ctx) {
  VARR_DESTROY (size_t, var_ref_ages);
  VARR_DESTROY (var_ref_t, var_refs);
  VARR_DESTROY (MIR_reg_t, insn_vars);
  VARR_DESTROY (size_t, changed_op_numbers);
  VARR_DESTROY (MIR_op_t, last_right_ops);
  bitmap_destroy (vars_bitmap);
  gen_free (gen_ctx, gen_ctx->combine_ctx);
  gen_ctx->combine_ctx = NULL;
}

static void remove_property_insns (gen_ctx_t gen_ctx) {
  MIR_insn_t insn, next_insn;
  for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
       insn = next_insn) {
    next_insn = DLIST_NEXT (MIR_insn_t, insn);
    if (insn->code == MIR_PRSET || insn->code == MIR_PRBEQ || insn->code == MIR_PRBNE)
      remove_property_insn (gen_ctx, insn);
  }
}

/* New Page */

/* Dead code elimnination */

#define live_out out

static void dead_code_elimination (gen_ctx_t gen_ctx) {
  MIR_alloc_t alloc = gen_alloc (gen_ctx);
  MIR_insn_t insn, nop_insn;
  bb_insn_t bb_insn, prev_bb_insn;
  MIR_reg_t var, early_clobbered_hard_reg1, early_clobbered_hard_reg2;
  int op_num, reg_def_p, dead_p;
  bitmap_t live;
  insn_var_iterator_t insn_var_iter;
  long dead_insns_num = 0;
  bitmap_t global_hard_regs
    = _MIR_get_module_global_var_hard_regs (gen_ctx->ctx, curr_func_item->module);

  gen_assert (optimize_level > 0);
  DEBUG (2, { fprintf (debug_file, "+++++++++++++Dead code elimination:\n"); });
  live = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb)) {
    bitmap_copy (live, bb->live_out);
    for (bb_insn = DLIST_TAIL (bb_insn_t, bb->bb_insns); bb_insn != NULL; bb_insn = prev_bb_insn) {
      prev_bb_insn = DLIST_PREV (bb_insn_t, bb_insn);
      insn = bb_insn->insn;
      reg_def_p = FALSE;
      dead_p = TRUE;
      FOREACH_OUT_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
        reg_def_p = TRUE;
        if (bitmap_clear_bit_p (live, var) || bitmap_bit_p (addr_regs, var)) dead_p = FALSE;
      }
      if (!reg_def_p) dead_p = FALSE;
      if (dead_p && !MIR_call_code_p (insn->code) && !MIR_atomic_code_p (insn->code)
          && insn->code != MIR_RET && insn->code != MIR_JRET && insn->code != MIR_ALLOCA
          && insn->code != MIR_BSTART && insn->code != MIR_BEND && insn->code != MIR_VA_START
          && insn->code != MIR_VA_ARG && insn->code != MIR_VA_END
          && !(MIR_overflow_insn_code_p (insn->code)
               && reachable_bo_exists_p (DLIST_NEXT (bb_insn_t, bb_insn)))
          && !(insn->ops[0].mode == MIR_OP_VAR
               && (insn->ops[0].u.var == FP_HARD_REG || insn->ops[0].u.var == SP_HARD_REG))) {
        DEBUG (2, {
          fprintf (debug_file, "  Removing dead insn %-5lu", (unsigned long) bb_insn->index);
          MIR_output_insn (gen_ctx->ctx, debug_file, insn, curr_func_item->u.func, TRUE);
        });
        if (DLIST_HEAD (bb_insn_t, bb->bb_insns) == DLIST_TAIL (bb_insn_t, bb->bb_insns)) {
          gen_assert (bb_insn == DLIST_HEAD (bb_insn_t, bb->bb_insns));
          nop_insn = MIR_new_insn_arr (gen_ctx->ctx, MIR_USE, 0, NULL);
          DEBUG (2, {
            fprintf (debug_file,
                     "  Adding nop to keep bb%lu non-empty: ", (unsigned long) bb->index);
            MIR_output_insn (gen_ctx->ctx, debug_file, nop_insn, curr_func_item->u.func, TRUE);
          });
          gen_add_insn_after (gen_ctx, insn, nop_insn);
        }
        gen_delete_insn (gen_ctx, insn);
        dead_insns_num++;
        continue;
      }
      if (MIR_call_code_p (insn->code)) {
        bitmap_and_compl (live, live, call_used_hard_regs[MIR_T_UNDEF]);
        if (global_hard_regs != NULL) bitmap_ior (live, live, global_hard_regs);
      }
      FOREACH_IN_INSN_VAR (gen_ctx, insn_var_iter, insn, var, op_num) {
        bitmap_set_bit_p (live, var);
      }
      target_get_early_clobbered_hard_regs (insn, &early_clobbered_hard_reg1,
                                            &early_clobbered_hard_reg2);
      if (early_clobbered_hard_reg1 != MIR_NON_VAR)
        bitmap_clear_bit_p (live, early_clobbered_hard_reg1);
      if (early_clobbered_hard_reg2 != MIR_NON_VAR)
        bitmap_clear_bit_p (live, early_clobbered_hard_reg2);
      if (MIR_call_code_p (insn->code)) bitmap_ior (live, live, bb_insn->call_hard_reg_args);
    }
  }
  bitmap_destroy (live);
  DEBUG (1, { fprintf (debug_file, "%5ld removed dead insns\n", dead_insns_num); });
}

#undef live_out

/* New Page */

#if MIR_GEN_CALL_TRACE
static void *print_and_execute_wrapper (gen_ctx_t gen_ctx, MIR_item_t called_func) {
  gen_assert (called_func->item_type == MIR_func_item);
  fprintf (stderr, "Calling %s\n", called_func->u.func->name);
  return load_machine_code_atomic (called_func->u.func);
}
#endif

static const int collect_bb_stat_p = FALSE;

#if !MIR_NO_DBINFO
/* The ssa pass aliases `reg_name` to a gen_ctx field via a macro; it is no
   longer needed here and would clobber MIR_dbvar's `loc.reg_name`. */
#undef reg_name
/* Look up the MIR register for NAME without aborting when it is absent.
   Returns MIR_NON_VAR (0) when NAME is not a declared register of FUNC. */
static MIR_reg_t gen_safe_reg_lookup (MIR_context_t ctx, MIR_func_t func, const char *name) {
  if (name == NULL || name[0] == '\0') return MIR_NON_VAR;
  for (size_t i = 0; i < VARR_LENGTH (MIR_var_t, func->vars); i++)
    if (strcmp (VARR_GET (MIR_var_t, func->vars, i).name, name) == 0)
      return MIR_reg (ctx, name, func);
  return MIR_NON_VAR;
}

/* -g keystone (part 1): before register allocation, mark every source-named
   variable's MIR register so assign() gives it a dedicated stack home.  This
   keeps the variable at a stable, debugger-addressable location instead of an
   ephemeral hard register. */
/* Length of NAME's source part: the SSA pass names later definitions of a
   variable NAME@<n>, and conventional-SSA copies append %<n>. */
static size_t debug_base_name_len (const char *name) {
  size_t len = strcspn (name, "@%");
  return name[len] == '\0' ? len : (name[len + 1] >= '0' && name[len + 1] <= '9' ? len : strlen (name));
}

/* -g, start of a function's register work: note its source-named registers
   (coalescing prefers them as the name of a merged set) and forget the stale
   marks of the previous function. */
static void debug_count_defs (gen_ctx_t gen_ctx, int sign);

/* The register holding the base of the front end's frame area ("fp", see
   classyc's FP_NAME), when FUNC has variables there; else MIR_NON_VAR.  Those
   variables are found through it, so under -g it gets a home like a named
   variable: in a hard register it could be reused once its last use is past,
   or clobbered by a call. */
static MIR_reg_t debug_frame_base_reg (gen_ctx_t gen_ctx) {
  MIR_func_t func = curr_func_item->u.func;
  if (func->dbinfo == NULL) return MIR_NON_VAR;
  for (uint32_t k = 0; k < func->dbinfo->num_vars; k++)
    if (func->dbinfo->vars[k].loc_kind == MIR_DBLOC_FRAME) {
      MIR_reg_t reg = gen_safe_reg_lookup (gen_ctx->ctx, func, "fp");
      return reg == MIR_NON_VAR ? MIR_NON_VAR : reg + MAX_HARD_REG;
    }
  return MIR_NON_VAR;
}

static void setup_debug_var_regs (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  bitmap_clear (debug_stale_regs);
  bitmap_clear (debug_var_regs);
  bitmap_clear (debug_stale_frame);
  if (func->dbinfo == NULL) return;
  for (uint32_t k = 0; k < func->dbinfo->num_vars; k++) {
    if (func->dbinfo->vars[k].loc_kind != MIR_DBLOC_REG) continue;
    MIR_reg_t reg = gen_safe_reg_lookup (ctx, func, func->dbinfo->vars[k].loc.reg_name);
    if (reg != MIR_NON_VAR) bitmap_set_bit_p (debug_var_regs, reg + MAX_HARD_REG);
  }
  MIR_reg_t fp = debug_frame_base_reg (gen_ctx);
  if (fp != MIR_NON_VAR) bitmap_set_bit_p (debug_var_regs, fp);
  VARR_TRUNC (uint64_t, debug_def_counts, 0);
  VARR_TRUNC (uint32_t, debug_source_reg_cache, 0);
  if (optimize_level >= 2) debug_count_defs (gen_ctx, 1);
}

/* The source-named register REG is, or is an SSA version of; MIR_NON_VAR if
   none. */
static MIR_reg_t debug_source_reg (gen_ctx_t gen_ctx, MIR_reg_t reg) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  MIR_reg_t src = MIR_NON_VAR;
  size_t nel;
  bitmap_iterator_t bi;
  if (reg <= MAX_HARD_REG) return MIR_NON_VAR;
  while (VARR_LENGTH (uint32_t, debug_source_reg_cache) <= reg)
    VARR_PUSH (uint32_t, debug_source_reg_cache, MIR_NON_VAR);
  MIR_reg_t cached = VARR_GET (uint32_t, debug_source_reg_cache, reg);
  if (cached == MAX_HARD_REG) return MIR_NON_VAR;
  if (cached != MIR_NON_VAR) return cached;
  if (bitmap_bit_p (debug_var_regs, reg)) {
    src = reg;
  } else {
    const char *name = MIR_reg_name (ctx, reg - MAX_HARD_REG, func);
    size_t len = debug_base_name_len (name);
    if (name[len] != '\0') {
      FOREACH_BITMAP_BIT (bi, debug_var_regs, nel) {
        const char *vname = MIR_reg_name (ctx, (MIR_reg_t) nel - MAX_HARD_REG, func);
        if (strlen (vname) == len && strncmp (vname, name, len) == 0) {
          src = (MIR_reg_t) nel;
          break;
        }
      }
    }
  }
  VARR_SET (uint32_t, debug_source_reg_cache, reg, src == MIR_NON_VAR ? MAX_HARD_REG : src);
  return src;
}

/* Add (SIGN 1) or subtract (-1) the writes of each source-named register,
   its SSA versions included, to debug_def_counts. */
static void debug_count_defs (gen_ctx_t gen_ctx, int sign) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  if (bitmap_empty_p (debug_var_regs)) return;
  for (MIR_insn_t insn = DLIST_HEAD (MIR_insn_t, func->insns); insn != NULL;
       insn = DLIST_NEXT (MIR_insn_t, insn))
    for (size_t i = 0; i < insn->nops; i++) {
      int out_p;
      MIR_op_t *op = &insn->ops[i];
      if (op->mode != MIR_OP_VAR || op->u.var <= MAX_HARD_REG) continue;
      MIR_insn_op_mode (ctx, insn, i, &out_p);
      if (!out_p) continue;
      MIR_reg_t src = debug_source_reg (gen_ctx, op->u.var);
      if (src == MIR_NON_VAR) continue;
      while (VARR_LENGTH (uint64_t, debug_def_counts) <= src) VARR_PUSH (uint64_t, debug_def_counts, 0);
      VARR_SET (uint64_t, debug_def_counts, src, VARR_GET (uint64_t, debug_def_counts, src) + sign);
    }
}

/* DSE is deleting store INSN.  If it wrote the front end's frame area, the
   variable there (the one at the greatest offset not above the store's) no
   longer holds what the program put in it: mark it stale.  A later surviving
   store supplies the value instead, and a store beyond the variable's size is
   compiler scratch.  A store into the area at an unknown offset marks every
   frame variable. */
static void debug_note_dead_store (gen_ctx_t gen_ctx, MIR_insn_t insn) {
  MIR_func_t func = curr_func_item->u.func;
  MIR_reg_t fp = debug_frame_base_reg (gen_ctx);
  uint32_t nloc = insn->ops[0].u.var_mem.nloc;
  if (fp == MIR_NON_VAR || nloc == 0) return;
  for (MIR_insn_t later = DLIST_NEXT (MIR_insn_t, insn); later != NULL;
       later = DLIST_NEXT (MIR_insn_t, later))
    if (move_code_p (later->code) && later->ops[0].mode == MIR_OP_VAR_MEM
        && later->ops[0].u.var_mem.nloc == nloc)
      return;
  mem_attr_t *ma = &VARR_ADDR (mem_attr_t, mem_attrs)[nloc];
  if (!(ma->alloca_flag & (MAY_ALLOCA | MUST_ALLOCA))) return;
  int known_p = ma->disp_def_p && ma->def_insn != NULL && ma->def_insn->code == MIR_ALLOCA
                && ma->def_insn->ops[0].mode == MIR_OP_VAR
                && debug_source_reg (gen_ctx, ma->def_insn->ops[0].u.var) == fp;
  int best = -1;
  for (uint32_t k = 0; k < func->dbinfo->num_vars; k++) {
    MIR_dbvar_t *v = &func->dbinfo->vars[k];
    if (v->loc_kind != MIR_DBLOC_FRAME) continue;
    if (!known_p)
      bitmap_set_bit_p (debug_stale_frame, k);
    else if (v->loc.frame_offset <= ma->disp) {
      MIR_dbtype_t *type = MIR_dbinfo_get_type (curr_func_item->module, v->type_id);
      if ((type == NULL || type->byte_size == 0
           || ma->disp < v->loc.frame_offset + (int64_t) type->byte_size)
          && (best < 0 || v->loc.frame_offset > func->dbinfo->vars[best].loc.frame_offset))
        best = (int) k;
    }
  }
  if (best >= 0) bitmap_set_bit_p (debug_stale_frame, (size_t) best);
}

/* -O2 rewrites a source variable's later definitions into new registers (and
   copy propagation, coalescing and DCE can drop its own register's writes), so
   its stack home stops tracking the variable: gdb would print a stale value.
   Until variable locations become DWARF location lists, mark such variables
   stale so they get no location and gdb says <optimized out>.  A variable
   stays trusted when its own register is still written (or is a parameter),
   no renamed version of it survives, and coalescing merged none of it into a
   set named after another register (marked in coalesce). */
static void setup_debug_stale_regs (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  bitmap_t written = temp_bitmap;
  size_t nel;
  bitmap_iterator_t bi;

  if (optimize_level < 2 || bitmap_empty_p (debug_var_regs)) return;
  bitmap_clear (written);
  /* Take away the writes of each register itself that are left (a version
     left over makes the variable stale anyway): fewer writes than on entry
     means optimization removed some, and the home misses those values. */
  for (MIR_insn_t insn = DLIST_HEAD (MIR_insn_t, func->insns); insn != NULL;
       insn = DLIST_NEXT (MIR_insn_t, insn)) {
    for (size_t i = 0; i < insn->nops; i++) {
      int out_p;
      MIR_op_t *op = &insn->ops[i];
      if (op->mode != MIR_OP_VAR || op->u.var <= MAX_HARD_REG) continue;
      MIR_insn_op_mode (ctx, insn, i, &out_p);
      if (out_p) bitmap_set_bit_p (written, op->u.var);
      MIR_reg_t src = debug_source_reg (gen_ctx, op->u.var);
      if (src != MIR_NON_VAR && src != op->u.var) bitmap_set_bit_p (debug_stale_regs, src);
      if (out_p && src == op->u.var && src < VARR_LENGTH (uint64_t, debug_def_counts))
        VARR_SET (uint64_t, debug_def_counts, src, VARR_GET (uint64_t, debug_def_counts, src) - 1);
    }
  }
  FOREACH_BITMAP_BIT (bi, debug_var_regs, nel) {
    MIR_reg_t reg = (MIR_reg_t) nel;
    const char *name = MIR_reg_name (ctx, reg - MAX_HARD_REG, func);
    int arg_p = FALSE;
    for (uint32_t j = 0; j < func->nargs && !arg_p; j++)
      arg_p = strcmp (VARR_GET (MIR_var_t, func->vars, j).name, name) == 0;
    if ((!arg_p && !bitmap_bit_p (written, reg))
        || (reg < VARR_LENGTH (uint64_t, debug_def_counts)
            && (int64_t) VARR_GET (uint64_t, debug_def_counts, reg) > 0))
      bitmap_set_bit_p (debug_stale_regs, reg);
  }
}

static void setup_debug_home_regs (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  bitmap_clear (debug_home_regs);
  if (func->dbinfo == NULL || func->dbinfo->num_vars == 0) return;
  MIR_reg_t max_var = get_max_var (gen_ctx);
  setup_debug_stale_regs (gen_ctx);
  for (uint32_t i = 0; i < func->dbinfo->num_vars; i++) {
    MIR_dbvar_t *v = &func->dbinfo->vars[i];
    if (v->loc_kind != MIR_DBLOC_REG) continue;
    MIR_reg_t reg = gen_safe_reg_lookup (ctx, func, v->loc.reg_name);
    if (reg == MIR_NON_VAR) continue;
    reg += MAX_HARD_REG;
    if (reg > max_var) continue;
    /* Do not override regs tied to a fixed hard register. */
    if (bitmap_bit_p (tied_regs, reg)) continue;
    /* No home for a variable whose location will be dropped anyway. */
    if (bitmap_bit_p (debug_stale_regs, reg)) continue;
    bitmap_set_bit_p (debug_home_regs, reg);
  }
  MIR_reg_t fp = debug_frame_base_reg (gen_ctx);
  if (fp != MIR_NON_VAR && fp <= max_var && !bitmap_bit_p (tied_regs, fp)
      && !bitmap_bit_p (debug_stale_regs, fp))
    bitmap_set_bit_p (debug_home_regs, fp);
}

/* target_dwarf_reg_num: maps a MIR hard register to its DWARF register number
   for the current ABI.  x86_64 and aarch64 implement it; on every other
   architecture we substitute a -1-returning stub so dbvar location resolution
   simply omits variable locations (the call sites already treat a negative
   return as "skip this variable").  When a ppc64 / s390x / riscv64
   implementation lands in the matching mir-gen-<arch>.c file, drop the stub
   from that arch's branch below. */
#if !defined(__x86_64__) && !defined(_M_AMD64) && !defined(_M_X64) && !defined(__aarch64__)
static int target_dwarf_reg_num (MIR_reg_t hard_reg MIR_UNUSED) { return -1; }
#endif

/* -g keystone (part 2): after register allocation, resolve each source-named
   variable to its concrete machine location and write it back into dbinfo so a
   DWARF emitter (b2obj) can produce a real DW_OP location.  Mirrors the way the
   line map is captured during target_translate. */
static void record_dbvar_locations (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_func_t func = curr_func_item->u.func;
  if (func->dbinfo == NULL || func->dbinfo->num_vars == 0) return;
  MIR_reg_t max_var = get_max_var (gen_ctx);
  MIR_reg_t base_hard_reg = target_get_stack_slot_base_reg (gen_ctx);
  int base_dwarf_reg = target_dwarf_reg_num (base_hard_reg);
  /* The MIR "fp" register holds the base of the alloca'd frame area that backs
     aggregate/address-taken locals (see classyc's FP_NAME).  Resolve it once so
     frame variables can be expressed relative to its final machine location. */
  MIR_reg_t fp_loc = MIR_NON_VAR;
  MIR_type_t fp_type = MIR_T_I64;
  {
    MIR_reg_t fpreg = gen_safe_reg_lookup (ctx, func, "fp");
    if (fpreg != MIR_NON_VAR && (fpreg += MAX_HARD_REG) <= max_var
        && !bitmap_bit_p (debug_stale_regs, fpreg)) {
      fp_loc = VARR_GET (MIR_reg_t, reg_renumber, fpreg);
      fp_type = MIR_reg_type (ctx, fpreg - MAX_HARD_REG, func);
    }
  }
  for (uint32_t i = 0; i < func->dbinfo->num_vars; i++) {
    MIR_dbvar_t *v = &func->dbinfo->vars[i];
    v->mach_kind = MIR_DBMACH_NONE;
    v->mach_deref = 0;
    if (v->loc_kind == MIR_DBLOC_REG) {
      MIR_reg_t reg = gen_safe_reg_lookup (ctx, func, v->loc.reg_name);
      if (reg == MIR_NON_VAR) continue;
      reg += MAX_HARD_REG;
      if (reg > max_var || bitmap_bit_p (debug_stale_regs, reg)) continue;
      MIR_reg_t loc = VARR_GET (MIR_reg_t, reg_renumber, reg);
      if (loc == MIR_NON_VAR) continue; /* unallocated (e.g. never used) */
      MIR_type_t type = MIR_reg_type (ctx, reg - MAX_HARD_REG, func);
      if (loc <= MAX_HARD_REG) {
        int dwarf = target_dwarf_reg_num (loc);
        if (dwarf < 0) continue;
        v->mach_kind = MIR_DBMACH_REG;
        v->mach_reg = (uint16_t) dwarf;
      } else {
        MIR_disp_t offset = target_get_stack_slot_offset (gen_ctx, type, loc - MAX_HARD_REG - 1);
        if (base_dwarf_reg < 0) continue;
        v->mach_kind = MIR_DBMACH_MEM;
        v->mach_reg = (uint16_t) base_dwarf_reg;
        v->mach_offset = (int32_t) offset;
      }
    } else if (v->loc_kind == MIR_DBLOC_FRAME) {
      /* Address = value-of(fp) + frame_offset.  fp has a debug home (see
         setup_debug_home_regs), so the variable is at [[base + slot] + off].
         fp in a hard register (no home: tied, or stale) could be reused after
         its last use or clobbered by a call, so then there is no location and
         the debugger says <optimized out>. */
      if (fp_loc == MIR_NON_VAR || fp_loc <= MAX_HARD_REG || base_dwarf_reg < 0
          || bitmap_bit_p (debug_stale_frame, i))
        continue;
      MIR_disp_t slot_off
        = target_get_stack_slot_offset (gen_ctx, fp_type, fp_loc - MAX_HARD_REG - 1);
      v->mach_kind = MIR_DBMACH_MEM;
      v->mach_reg = (uint16_t) base_dwarf_reg;
      v->mach_offset = (int32_t) slot_off;
      v->mach_deref = 1;
      v->mach_offset2 = (int32_t) v->loc.frame_offset;
    }
  }
}
#endif /* !MIR_NO_DBINFO */

/* RSS + rough IR size after a pass (for memory-growth hunts on -O2). */
static void gen_profile_ir_size (gen_ctx_t gen_ctx, const char *pass) {
  size_t ninsns = 0, nvars = 0, nbbs = 0;
  if (!gen_profile_enabled () || curr_func_item == NULL) return;
  for (MIR_insn_t in = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); in != NULL;
       in = DLIST_NEXT (MIR_insn_t, in))
    ninsns++;
  if (curr_func_item->u.func->vars != NULL)
    nvars = VARR_LENGTH (MIR_var_t, curr_func_item->u.func->vars);
  if (curr_cfg != NULL)
    for (bb_t bb = DLIST_HEAD (bb_t, curr_cfg->bbs); bb != NULL; bb = DLIST_NEXT (bb_t, bb))
      nbbs++;
  fprintf (stderr, "  PROF size after %-20s insns=%zu vars=%zu max_var=%u bbs=%zu rss=%ld KB\n",
           pass, ninsns, nvars, (unsigned) get_max_var (gen_ctx), nbbs, gen_profile_rss_kb ());
  fflush (stderr);
}

static void *generate_func_code (MIR_context_t ctx, MIR_item_t func_item, int machine_code_p) {
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  uint8_t *code;
  void *machine_code = NULL;
  void *call_addr;
  size_t code_len = 0;
  double gen_t0 = real_usec_time ();
  size_t ninsns0 = 0;
#if !MIR_NO_GEN_DEBUG
  double start_time = gen_t0;
#endif
  uint32_t bbs_num;

  gen_assert (func_item->item_type == MIR_func_item && func_item->data == NULL);
  machine_code = load_machine_code_atomic (func_item->u.func);
  if (machine_code != NULL || !claim_machine_code_generation_atomic (func_item->u.func)) {
    machine_code = machine_code == NULL ? wait_for_machine_code_generation (func_item->u.func) : machine_code;
    if (machine_code_generation_in_progress_p (machine_code))
      machine_code = wait_for_machine_code_generation (func_item->u.func);
    call_addr = wait_for_call_addr_generation (func_item->u.func);
    gen_assert (call_addr != NULL);
    _MIR_redirect_thunk (ctx, func_item->addr, call_addr);
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++The code for %s has been already generated\n",
               MIR_item_name (ctx, func_item));
    });
    return func_item->addr;
  }
  ninsns0 = DLIST_LENGTH (MIR_insn_t, func_item->u.func->insns);
  DEBUG (0, {
    fprintf (debug_file, "Code generation of function %s:\n", MIR_item_name (ctx, func_item));
  });
  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++MIR before generator:\n");
    MIR_output_item (ctx, debug_file, func_item);
  });
  curr_func_item = func_item;
  {
    double _pt = real_usec_time ();
    _MIR_duplicate_func_insns (ctx, func_item);
    gen_profile_mark ("duplicate_func_insns", _pt);
  }
  /* TLS: rewrite mov r, ref(tls_item) → call mir.tls_addr(mod, off) before CFG. */
  {
    double _pt = real_usec_time ();
    lower_tls_refs (gen_ctx);
    gen_profile_mark ("lower_tls_refs", _pt);
  }
  curr_cfg = func_item->data = gen_malloc (gen_ctx, sizeof (struct func_cfg));
  {
    double _pt = real_usec_time ();
    build_func_cfg (gen_ctx);
    gen_profile_mark ("build_func_cfg", _pt);
  }
  bbs_num = curr_bb_index;
  if (gen_profile_enabled ()) {
    size_t ninsns = 0, nvars = 0;
    for (MIR_insn_t in = DLIST_HEAD (MIR_insn_t, func_item->u.func->insns); in != NULL;
         in = DLIST_NEXT (MIR_insn_t, in))
      ninsns++;
    if (func_item->u.func->vars != NULL) nvars = VARR_LENGTH (MIR_var_t, func_item->u.func->vars);
    fprintf (stderr, "  PROF stats %s: insns=%zu vars=%zu max_var=%u bbs=%u O%u\n",
             MIR_item_name (ctx, func_item), ninsns, nvars, (unsigned) get_max_var (gen_ctx),
             (unsigned) bbs_num, (unsigned) optimize_level);
    fflush (stderr);
  }
  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++MIR after building CFG:\n");
    print_CFG (gen_ctx, TRUE, FALSE, TRUE, FALSE, NULL);
  });
  gen_profile_ir_size (gen_ctx, "cfg");
  if (optimize_level >= 2 && !addr_insn_p) {
    double _pt = real_usec_time ();
    if (!gen_skip_p_1 (gen_ctx, "clone_bbs") && clone_bbs (gen_ctx)) {
      /* do not clone bbs before addr transformation: it can prevent addr transformations */
      DEBUG (2, {
        fprintf (debug_file, "+++++++++++++MIR after cloning BBs:\n");
        print_CFG (gen_ctx, TRUE, FALSE, TRUE, FALSE, NULL);
      });
    }
    gen_profile_mark ("O2.clone_bbs", _pt);
    gen_profile_ir_size (gen_ctx, "clone_bbs");
  }
#if !MIR_NO_DBINFO
  setup_debug_var_regs (gen_ctx);
#endif
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    build_ssa (gen_ctx, !addr_insn_p);
    gen_profile_mark ("O2.build_ssa", _pt);
    gen_profile_ir_size (gen_ctx, "build_ssa");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after building SSA%s:\n",
               addr_insn_p ? " for address transformation" : "");
      print_varr_insns (gen_ctx, "undef init", undef_insns);
      print_varr_insns (gen_ctx, "arg init", arg_bb_insns);
      fprintf (debug_file, "\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
  }
  if (optimize_level >= 2 && addr_insn_p) {
    double _pt = real_usec_time ();
    DEBUG (2, { fprintf (debug_file, "+++++++++++++Transform Addr Insns and cloning BBs:\n"); });
    transform_addrs (gen_ctx);
    gen_profile_mark ("O2.transform_addrs", _pt);
    gen_profile_ir_size (gen_ctx, "transform_addrs");
    _pt = real_usec_time ();
    undo_build_ssa (gen_ctx);
    gen_profile_mark ("O2.undo_ssa(addr)", _pt);
    _pt = real_usec_time ();
#if !MIR_NO_DBINFO
    debug_count_defs (gen_ctx, -1); /* cloning copies writes: count the copies */
#endif
    if (!gen_skip_p_1 (gen_ctx, "clone_bbs")) clone_bbs (gen_ctx);
#if !MIR_NO_DBINFO
    debug_count_defs (gen_ctx, 1);
#endif
    gen_profile_mark ("O2.clone_bbs(addr)", _pt);
    gen_profile_ir_size (gen_ctx, "clone_bbs(addr)");
    _pt = real_usec_time ();
    build_ssa (gen_ctx, TRUE);
    gen_profile_mark ("O2.build_ssa(addr)", _pt);
    gen_profile_ir_size (gen_ctx, "build_ssa(addr)");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after Addr Insns Transformation and cloning BBs:\n");
      print_varr_insns (gen_ctx, "undef init", undef_insns);
      print_varr_insns (gen_ctx, "arg init", arg_bb_insns);
      fprintf (debug_file, "\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    DEBUG (2, { fprintf (debug_file, "+++++++++++++GVN:\n"); });
    if (!gen_skip_p_1 (gen_ctx, "gvn")) gvn (gen_ctx);
    gen_profile_mark ("O2.gvn", _pt);
    gen_profile_ir_size (gen_ctx, "gvn");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after GVN:\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
    gvn_clear (gen_ctx);
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    DEBUG (2, { fprintf (debug_file, "+++++++++++++Copy Propagation:\n"); });
    if (!gen_skip_p_1 (gen_ctx, "copy_prop")) copy_prop (gen_ctx);
    gen_profile_mark ("O2.copy_prop", _pt);
    gen_profile_ir_size (gen_ctx, "copy_prop");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after Copy Propagation:\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    DEBUG (2, { fprintf (debug_file, "+++++++++++++DSE:\n"); });
    if (!gen_skip_p_1 (gen_ctx, "dse")) dse (gen_ctx);
    gen_profile_mark ("O2.dse", _pt);
    gen_profile_ir_size (gen_ctx, "dse");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after DSE:\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    ssa_dead_code_elimination (gen_ctx);
    gen_profile_mark ("O2.ssa_dce", _pt);
    gen_profile_ir_size (gen_ctx, "ssa_dce");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after dead code elimination:\n");
      print_CFG (gen_ctx, TRUE, TRUE, TRUE, TRUE, NULL);
    });
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    build_loop_tree (gen_ctx);
    DEBUG (2, { print_loop_tree (gen_ctx, TRUE); });
    if (!gen_skip_p_1 (gen_ctx, "licm") && licm (gen_ctx)) {
      DEBUG (2, {
        fprintf (debug_file, "+++++++++++++MIR after loop invariant motion:\n");
        print_CFG (gen_ctx, TRUE, TRUE, TRUE, TRUE, NULL);
      });
    }
    destroy_loop_tree (gen_ctx, curr_cfg->root_loop_node);
    curr_cfg->root_loop_node = NULL;
    gen_profile_mark ("O2.licm", _pt);
    gen_profile_ir_size (gen_ctx, "licm");
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    if (!gen_skip_p_1 (gen_ctx, "pressure_relief") && pressure_relief (gen_ctx)) {
      DEBUG (2, {
        fprintf (debug_file, "+++++++++++++MIR after pressure relief:\n");
        print_CFG (gen_ctx, TRUE, TRUE, TRUE, TRUE, NULL);
      });
    }
    gen_profile_mark ("O2.pressure_relief", _pt);
    gen_profile_ir_size (gen_ctx, "pressure_relief");
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    make_conventional_ssa (gen_ctx);
    gen_profile_mark ("O2.conventional_ssa", _pt);
    gen_profile_ir_size (gen_ctx, "conventional_ssa");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after transformation to conventional SSA:\n");
      print_CFG (gen_ctx, TRUE, TRUE, TRUE, TRUE, NULL);
    });
    _pt = real_usec_time ();
    if (!gen_skip_p_1 (gen_ctx, "ssa_combine")) ssa_combine (gen_ctx);
    gen_profile_mark ("O2.ssa_combine", _pt);
    gen_profile_ir_size (gen_ctx, "ssa_combine");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after ssa combine:\n");
      print_CFG (gen_ctx, TRUE, TRUE, TRUE, TRUE, NULL);
    });
    _pt = real_usec_time ();
    undo_build_ssa (gen_ctx);
    gen_profile_mark ("O2.undo_ssa", _pt);
    gen_profile_ir_size (gen_ctx, "undo_ssa");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after destroying ssa:\n");
      print_varr_insns (gen_ctx, "undef init", undef_insns);
      print_varr_insns (gen_ctx, "arg init", arg_bb_insns);
      fprintf (debug_file, "\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    DEBUG (2, { fprintf (debug_file, "+++++++++++++Jump optimization:\n"); });
    if (!gen_skip_p_1 (gen_ctx, "jump_opt")) jump_opt (gen_ctx);
    gen_profile_mark ("O2.jump_opt", _pt);
    gen_profile_ir_size (gen_ctx, "jump_opt");
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after Jump optimization:\n");
      print_CFG (gen_ctx, TRUE, FALSE, TRUE, TRUE, NULL);
    });
  }
  {
    double _pt = real_usec_time ();
    target_machinize (gen_ctx);
    make_io_dup_op_insns (gen_ctx);
    gen_profile_mark ("machinize", _pt);
  }
  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++MIR after machinize:\n");
    print_CFG (gen_ctx, FALSE, FALSE, TRUE, TRUE, NULL);
  });
  if (optimize_level >= 1) {
    double _pt = real_usec_time ();
    build_loop_tree (gen_ctx);
    gen_profile_mark ("build_loop_tree", _pt);
    DEBUG (2, { print_loop_tree (gen_ctx, TRUE); });
  }
  if (optimize_level >= 2) {
    double _pt = real_usec_time ();
    collect_moves (gen_ctx);
    if (!gen_skip_p_1 (gen_ctx, "coalesce") && consider_move_vars_only (gen_ctx)) {
      calculate_func_cfg_live_info (gen_ctx, FALSE);
      print_live_info (gen_ctx, "Live info before coalesce", TRUE, FALSE);
      coalesce (gen_ctx);
      DEBUG (2, {
        fprintf (debug_file, "+++++++++++++MIR after coalescing:\n");
        print_CFG (gen_ctx, TRUE, TRUE, TRUE, TRUE, output_bb_border_live_info);
      });
    }
    gen_profile_mark ("O2.coalesce", _pt);
    gen_profile_ir_size (gen_ctx, "coalesce");
  }
  consider_all_live_vars (gen_ctx);
  {
    double _pt = real_usec_time ();
    calculate_func_cfg_live_info (gen_ctx, TRUE);
    gen_profile_mark ("live_info_before_RA", _pt);
  }
  /* Rebuild addr_regs with current variable numbers.  Variable numbers can
     change after SSA rebuild following transform_addrs (e.g. SSA versions,
     conventional SSA copies).  The register allocator needs addr_regs to force
     address-taken variables onto the stack.

     Walk the function insn list rather than bb->bb_insns: at optimize_level 0
     the generator uses lightweight per-insn data and never populates
     bb->bb_insns, so a BB walk would clear addr_regs and leave it empty (then
     RA assigns address-taken locals to hard regs and transform_addr aborts). */
  if (addr_insn_p) {
    bitmap_clear (addr_regs);
    for (MIR_insn_t insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
         insn = DLIST_NEXT (MIR_insn_t, insn))
      if (MIR_addr_code_p (insn->code) && insn->ops[1].mode == MIR_OP_VAR)
        bitmap_set_bit_p (addr_regs, insn->ops[1].u.var);
  }
  print_live_info (gen_ctx, "Live info before RA", optimize_level > 0, TRUE);
#if !MIR_NO_DBINFO
  setup_debug_home_regs (gen_ctx);
#endif
  {
    double _pt = real_usec_time ();
    reg_alloc (gen_ctx);
    gen_profile_mark ("reg_alloc", _pt);
  }
#if !MIR_NO_DBINFO
  record_dbvar_locations (gen_ctx);
#endif
  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++MIR after RA:\n");
    print_CFG (gen_ctx, TRUE, FALSE, TRUE, FALSE, NULL);
  });
  if (optimize_level < 2 && machine_code_p) remove_property_insns (gen_ctx);
  if (optimize_level >= 1) {
    double _pt = real_usec_time ();
    consider_all_live_vars (gen_ctx);
    calculate_func_cfg_live_info (gen_ctx, FALSE);
    add_bb_insn_dead_vars (gen_ctx);
    print_live_info (gen_ctx, "Live info before combine", FALSE, FALSE);
    if (!gen_skip_p_1 (gen_ctx, "combine")) combine (gen_ctx, machine_code_p); /* After combine the BB live info is still valid */
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after combine:\n");
      print_CFG (gen_ctx, FALSE, FALSE, TRUE, FALSE, NULL);
    });
    dead_code_elimination (gen_ctx);
    gen_profile_mark ("combine+DCE", _pt);
    DEBUG (2, {
      fprintf (debug_file, "+++++++++++++MIR after dead code elimination after 2nd combine:\n");
      print_CFG (gen_ctx, TRUE, TRUE, TRUE, FALSE, output_bb_live_info);
    });
  }
  {
    double _pt = real_usec_time ();
    target_make_prolog_epilog (gen_ctx, func_used_hard_regs, func_stack_slots_num);
    target_split_insns (gen_ctx);
    gen_profile_mark ("prolog_epilog_split", _pt);
  }
  DEBUG (2, {
    fprintf (debug_file, "+++++++++++++MIR after forming prolog/epilog and insn splitting:\n");
    print_CFG (gen_ctx, FALSE, FALSE, TRUE, TRUE, NULL);
  });
  if (machine_code_p) {
    double _pt = real_usec_time ();
    code = target_translate (gen_ctx, &code_len);
    machine_code = _MIR_publish_code (ctx, code, code_len);
    call_addr = machine_code;
    target_rebase (gen_ctx, call_addr);
    gen_profile_mark ("translate+publish", _pt);
#if MIR_GEN_CALL_TRACE
    call_addr = _MIR_get_wrapper (ctx, func_item, print_and_execute_wrapper);
#endif
    DEBUG (2, {
      _MIR_dump_code (NULL, machine_code, code_len);
      fprintf (debug_file, "code size = %lu:\n", (unsigned long) code_len);
    });
    store_call_addr_atomic (func_item->u.func, call_addr);
    store_machine_code_atomic (func_item->u.func, machine_code);
    _MIR_redirect_thunk (ctx, func_item->addr, call_addr);
  }
  if (optimize_level != 0) destroy_loop_tree (gen_ctx, curr_cfg->root_loop_node);
  destroy_func_cfg (gen_ctx);
  if (collect_bb_stat_p) overall_bbs_num += bbs_num;
  if (!machine_code_p) return NULL;
  DEBUG (0, {
    fprintf (debug_file,
             "  Code generation for %s: %lu MIR insns (addr=%llx, len=%lu) -- time %.2f ms\n",
             MIR_item_name (ctx, func_item),
             (long unsigned) DLIST_LENGTH (MIR_insn_t, func_item->u.func->insns),
             (unsigned long long) machine_code, (unsigned long) code_len,
             (real_usec_time () - start_time) / 1000.0);
  });
  mir_gen_note (MIR_item_name (ctx, func_item), (real_usec_time () - gen_t0) / 1000.0,
                (unsigned long) ninsns0);
  _MIR_restore_func_insns (ctx, func_item);

  /* FIXME ??? We should use atomic here but c2mir does not implement them yet.  */
  func_item->u.func->machine_code = machine_code;
  func_item->u.func->machine_code_len = code_len; // Added for JIT->obj

  return func_item->addr;
}

void *MIR_gen (MIR_context_t ctx, MIR_item_t func_item) {
  return generate_func_code (ctx, func_item, TRUE);
}

void MIR_gen_set_debug_file (MIR_context_t ctx, FILE *f) {
#if !MIR_NO_GEN_DEBUG
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  if (gen_ctx == NULL) {
    fprintf (stderr, "Calling MIR_gen_set_debug_file before MIR_gen_init -- good bye\n");
    exit (1);
  }
  debug_file = f;
#endif
}

void MIR_gen_set_debug_level (MIR_context_t ctx, int level) {
#if !MIR_NO_GEN_DEBUG
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  if (gen_ctx == NULL) {
    fprintf (stderr, "Calling MIR_gen_set_debug_level before MIR_gen_init -- good bye\n");
    exit (1);
  }
  debug_level = level;
#endif
}

void MIR_gen_set_optimize_level (MIR_context_t ctx, unsigned int level) {
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  if (gen_ctx == NULL) {
    fprintf (stderr, "Calling MIR_gen_set_optimize_level before MIR_gen_init -- good bye\n");
    exit (1);
  }
  optimize_level = level;
}

void MIR_gen_set_save_relocs (MIR_context_t ctx, unsigned int level) {
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  if (gen_ctx == NULL) {
    fprintf (stderr, "Calling MIR_gen_set_save_relocs before MIR_gen_init -- good bye\n");
    exit (1);
  }
  gen_ctx->gen_object_file = level != 0;
}

void MIR_gen_get_addrpool (MIR_context_t ctx, const uint8_t **bytes, size_t *len,
                           const MIR_code_reloc_t **out_relocs, size_t *nrelocs) {
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  if (gen_ctx == NULL) {
    if (bytes) *bytes = NULL;
    if (len) *len = 0;
    if (out_relocs) *out_relocs = NULL;
    if (nrelocs) *nrelocs = 0;
    return;
  }
  if (bytes) *bytes = VARR_ADDR (uint8_t, gen_ctx->aot_addrpool);
  if (len) *len = VARR_LENGTH (uint8_t, gen_ctx->aot_addrpool);
  if (out_relocs) *out_relocs = VARR_ADDR (MIR_code_reloc_t, gen_ctx->aot_addrpool_relocs);
  if (nrelocs) *nrelocs = VARR_LENGTH (MIR_code_reloc_t, gen_ctx->aot_addrpool_relocs);
}


static void generate_bb_version_machine_code (gen_ctx_t gen_ctx, bb_version_t bb_version);
static void *bb_version_generator (gen_ctx_t gen_ctx, bb_version_t bb_version);

static bb_version_t get_bb_version (gen_ctx_t gen_ctx, bb_stub_t bb_stub, uint32_t n_attrs,
                                    spot_attr_t *attrs, int call_p, void **addr) {
  MIR_context_t ctx = gen_ctx->ctx;
  bb_version_t bb_version;

  if ((bb_version = DLIST_HEAD (bb_version_t, bb_stub->bb_versions)) != NULL) {
    VARR_PUSH (target_bb_version_t, target_succ_bb_versions, NULL);
    *addr = bb_version->addr;
    return bb_version;
  }
  bb_version = gen_malloc_and_mark_to_free (gen_ctx, sizeof (struct bb_version)
                                                       + (n_attrs <= 1 ? 0 : n_attrs)
                                                           * sizeof (spot_attr_t));
  target_init_bb_version_data (&bb_version->target_data);
  VARR_PUSH (target_bb_version_t, target_succ_bb_versions,
             call_p ? NULL : &bb_version->target_data);
  bb_version->bb_stub = bb_stub;
  bb_version->n_attrs = n_attrs;
  if (n_attrs != 0) memcpy (bb_version->attrs, attrs, n_attrs * sizeof (spot_attr_t));
  bb_version->call_p = call_p;
  DLIST_APPEND (bb_version_t, bb_stub->bb_versions, bb_version);
  bb_version->machine_code = NULL;
  *addr = bb_version->addr = _MIR_get_bb_thunk (ctx, bb_version, bb_wrapper);
  return bb_version;
}

/* create bb stubs and set up label data to the corresponding bb stub */
/* todo finish bb on calls ??? */
static void create_bb_stubs (gen_ctx_t gen_ctx) {
  MIR_context_t ctx = gen_ctx->ctx;
  MIR_insn_t insn, last_lab_insn;
  size_t n_bbs;
  int new_bb_p = TRUE;
  bb_stub_t bb_stubs;

  n_bbs = 0;
  for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
       insn = DLIST_NEXT (MIR_insn_t, insn)) {
    if (insn->code == MIR_LABEL || new_bb_p) {
      last_lab_insn = insn;
      if (insn->code == MIR_LABEL)
        for (insn = DLIST_NEXT (MIR_insn_t, insn); insn != NULL && insn->code == MIR_LABEL;
             last_lab_insn = insn, insn = DLIST_NEXT (MIR_insn_t, insn));
      insn = last_lab_insn;
      n_bbs++;
    }
    new_bb_p = MIR_any_branch_code_p (insn->code) || insn->code == MIR_RET || insn->code == MIR_JRET
               || insn->code == MIR_PRBEQ || insn->code == MIR_PRBNE;
  }
  curr_func_item->data = bb_stubs = gen_malloc (gen_ctx, sizeof (struct bb_stub) * n_bbs);
  n_bbs = 0;
  new_bb_p = TRUE;
  for (insn = DLIST_HEAD (MIR_insn_t, curr_func_item->u.func->insns); insn != NULL;
       insn = DLIST_NEXT (MIR_insn_t, insn)) {
    if (insn->code == MIR_LABEL || new_bb_p) {
      if (n_bbs != 0) bb_stubs[n_bbs - 1].last_insn = DLIST_PREV (MIR_insn_t, insn);
      bb_stubs[n_bbs].func_item = curr_func_item;
      bb_stubs[n_bbs].first_insn = insn;
      DLIST_INIT (bb_version_t, bb_stubs[n_bbs].bb_versions);
      last_lab_insn = insn;
      if (insn->code == MIR_LABEL) {
        insn->data = &bb_stubs[n_bbs];
        for (insn = DLIST_NEXT (MIR_insn_t, insn); insn != NULL && insn->code == MIR_LABEL;
             last_lab_insn = insn, insn = DLIST_NEXT (MIR_insn_t, insn))
          insn->data = &bb_stubs[n_bbs];
      }
      insn = last_lab_insn;
      n_bbs++;
    }
    new_bb_p = MIR_any_branch_code_p (insn->code) || insn->code == MIR_RET || insn->code == MIR_JRET
               || insn->code == MIR_PRBEQ || insn->code == MIR_PRBNE;
  }
  bb_stubs[n_bbs - 1].last_insn = DLIST_TAIL (MIR_insn_t, curr_func_item->u.func->insns);
#if !MIR_NO_GEN_DEBUG
  if (debug_file != NULL) {
    fprintf (debug_file, "BBs for lazy code generation:\n");
    for (size_t i = 0; i < n_bbs; i++) {
      fprintf (debug_file, "  BBStub%llx:\n", (long long unsigned) &bb_stubs[i]);
      for (insn = bb_stubs[i].first_insn;; insn = DLIST_NEXT (MIR_insn_t, insn)) {
        MIR_output_insn (ctx, debug_file, insn, curr_func_item->u.func, TRUE);
        if (insn == bb_stubs[i].last_insn) break;
      }
    }
  }
#endif
  for (MIR_lref_data_t lref = curr_func_item->u.func->first_lref; lref != NULL; lref = lref->next) {
    bb_stub_t lab_bb_stub = lref->label->data;
    void *addr, *addr2;
    (void) get_bb_version (gen_ctx, lab_bb_stub, 0, NULL, FALSE, &addr);
    if (lref->label2 != NULL) {
      lab_bb_stub = lref->label2->data;
      (void) get_bb_version (gen_ctx, lab_bb_stub, 0, NULL, FALSE, &addr2);
      addr = (void *) ((char *) addr - (char *) addr2);
    }
    addr = (void *) ((char *) addr + lref->disp);
    *(void **) lref->load_addr = addr;
  }
}

void MIR_gen_init (MIR_context_t ctx) {
  MIR_alloc_t alloc = MIR_get_alloc (ctx);
  gen_ctx_t gen_ctx, *gen_ctx_ptr = gen_ctx_loc (ctx);

  mir_gen_slow_n = 0;
  mir_gen_total_ms = 0;
  mir_gen_nfuncs = 0;
  memset (mir_gen_slow, 0, sizeof mir_gen_slow);

  *gen_ctx_ptr = gen_ctx = MIR_malloc (alloc, sizeof (struct gen_ctx));
  if (gen_ctx == NULL) util_error (gen_ctx, "no memory");

  gen_ctx->ctx = ctx;
#ifndef _WIN32
  pthread_mutex_init (&gen_ctx->lazy_gen_lock, NULL);
#endif
  optimize_level = 2;
  gen_ctx->target_ctx = NULL;
  gen_ctx->data_flow_ctx = NULL;
  gen_ctx->gvn_ctx = NULL;
  gen_ctx->lr_ctx = NULL;
  gen_ctx->ra_ctx = NULL;
  gen_ctx->combine_ctx = NULL;
  gen_ctx->gen_object_file = 0;
  VARR_CREATE (uint8_t, gen_ctx->aot_addrpool, alloc, 0);
  VARR_CREATE (MIR_code_reloc_t, gen_ctx->aot_addrpool_relocs, alloc, 0);
  VARR_CREATE (uint64_t, gen_ctx->aot_pool_vals, alloc, 0);
  VARR_CREATE (void_ptr_t, gen_ctx->aot_pool_syms, alloc, 0);
  VARR_CREATE (uint64_t, gen_ctx->aot_pool_offs, alloc, 0);
#if !MIR_NO_GEN_DEBUG
  debug_file = NULL;
  debug_level = 100;
#endif
  VARR_CREATE (void_ptr_t, to_free, alloc, 0);
  addr_insn_p = FALSE;
  VARR_CREATE (MIR_op_t, temp_ops, alloc, 16);
  VARR_CREATE (MIR_insn_t, temp_insns, alloc, 16);
  VARR_CREATE (MIR_insn_t, temp_insns2, alloc, 16);
  VARR_CREATE (bb_insn_t, temp_bb_insns, alloc, 16);
  VARR_CREATE (bb_insn_t, temp_bb_insns2, alloc, 16);
  VARR_CREATE (loop_node_t, loop_nodes, alloc, 32);
  VARR_CREATE (loop_node_t, queue_nodes, alloc, 32);
  VARR_CREATE (loop_node_t, loop_entries, alloc, 16);
  VARR_CREATE (mem_attr_t, mem_attrs, alloc, 32);
  VARR_CREATE (target_bb_version_t, target_succ_bb_versions, alloc, 16);
  VARR_CREATE (void_ptr_t, succ_bb_addrs, alloc, 16);
  VARR_CREATE (spot_attr_t, spot_attrs, alloc, 32);
  VARR_CREATE (spot_attr_t, spot2attr, alloc, 32);
  temp_bitmap = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  temp_bitmap2 = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  temp_bitmap3 = bitmap_create2 (alloc, DEFAULT_INIT_BITMAP_BITS_NUM);
  init_dead_vars (gen_ctx);
  init_data_flow (gen_ctx);
  init_ssa (gen_ctx);
  init_gvn (gen_ctx);
  init_live_ranges (gen_ctx);
  init_coalesce (gen_ctx);
  init_ra (gen_ctx);
  init_combine (gen_ctx);
  target_init (gen_ctx);
  max_int_hard_regs = max_fp_hard_regs = 0;
  for (int i = 0; i <= MAX_HARD_REG; i++) {
    if (target_fixed_hard_reg_p (i)) continue;
    target_hard_reg_type_ok_p (i, MIR_T_I32) ? max_int_hard_regs++ : max_fp_hard_regs++;
  }
  for (MIR_type_t type = MIR_T_I8; type < MIR_T_BOUND; type++) {
    call_used_hard_regs[type] = bitmap_create2 (alloc, MAX_HARD_REG + 1);
    for (int i = 0; i <= MAX_HARD_REG; i++) {
      /* We need call_used_hard_regs even for fixed regs in combine. */
      if (target_call_used_hard_reg_p (i, type)) bitmap_set_bit_p (call_used_hard_regs[type], i);
    }
  }
  tied_regs = bitmap_create2 (alloc, 256);
  addr_regs = bitmap_create2 (alloc, 256);
#if !MIR_NO_DBINFO
  debug_home_regs = bitmap_create2 (alloc, 256);
  debug_stale_regs = bitmap_create2 (alloc, 256);
  debug_var_regs = bitmap_create2 (alloc, 256);
  debug_stale_frame = bitmap_create2 (alloc, 64);
  VARR_CREATE (uint64_t, debug_def_counts, alloc, 256);
  VARR_CREATE (uint32_t, debug_source_reg_cache, alloc, 256);
#endif
  insn_to_consider = bitmap_create2 (alloc, 1024);
  func_used_hard_regs = bitmap_create2 (alloc, MAX_HARD_REG + 1);
  bb_wrapper = _MIR_get_bb_wrapper (ctx, gen_ctx, bb_version_generator);
  overall_bbs_num = overall_gen_bbs_num = 0;
}

void MIR_gen_finish (MIR_context_t ctx) {
  gen_ctx_t *gen_ctx_ptr = gen_ctx_loc (ctx), gen_ctx = *gen_ctx_ptr;

  if (gen_ctx == NULL) {
    fprintf (stderr, "Calling MIR_gen_finish before MIR_gen_init -- good bye\n");
    exit (1);
  }
  finish_data_flow (gen_ctx);
  finish_ssa (gen_ctx);
  finish_gvn (gen_ctx);
  finish_live_ranges (gen_ctx);
  finish_coalesce (gen_ctx);
  finish_ra (gen_ctx);
  finish_combine (gen_ctx);
  for (MIR_type_t type = MIR_T_I8; type < MIR_T_BOUND; type++)
    bitmap_destroy (call_used_hard_regs[type]);
  bitmap_destroy (tied_regs);
  bitmap_destroy (addr_regs);
#if !MIR_NO_DBINFO
  bitmap_destroy (debug_home_regs);
  bitmap_destroy (debug_stale_regs);
  bitmap_destroy (debug_var_regs);
  bitmap_destroy (debug_stale_frame);
  VARR_DESTROY (uint64_t, debug_def_counts);
  VARR_DESTROY (uint32_t, debug_source_reg_cache);
#endif
  bitmap_destroy (insn_to_consider);
  bitmap_destroy (func_used_hard_regs);
  target_finish (gen_ctx);
  VARR_DESTROY (uint8_t, gen_ctx->aot_addrpool);
  VARR_DESTROY (MIR_code_reloc_t, gen_ctx->aot_addrpool_relocs);
  VARR_DESTROY (uint64_t, gen_ctx->aot_pool_vals);
  VARR_DESTROY (void_ptr_t, gen_ctx->aot_pool_syms);
  VARR_DESTROY (uint64_t, gen_ctx->aot_pool_offs);
  finish_dead_vars (gen_ctx);
  gen_free (gen_ctx, gen_ctx->data_flow_ctx);
  bitmap_destroy (temp_bitmap);
  bitmap_destroy (temp_bitmap2);
  bitmap_destroy (temp_bitmap3);
  VARR_DESTROY (MIR_op_t, temp_ops);
  VARR_DESTROY (MIR_insn_t, temp_insns);
  VARR_DESTROY (MIR_insn_t, temp_insns2);
  VARR_DESTROY (bb_insn_t, temp_bb_insns);
  VARR_DESTROY (bb_insn_t, temp_bb_insns2);
  VARR_DESTROY (loop_node_t, loop_nodes);
  VARR_DESTROY (loop_node_t, queue_nodes);
  VARR_DESTROY (loop_node_t, loop_entries);
  VARR_DESTROY (mem_attr_t, mem_attrs);
  VARR_DESTROY (target_bb_version_t, target_succ_bb_versions);
  VARR_DESTROY (void_ptr_t, succ_bb_addrs);
  VARR_DESTROY (spot_attr_t, spot_attrs);
  VARR_DESTROY (spot_attr_t, spot2attr);
  while (VARR_LENGTH (void_ptr_t, to_free) != 0) gen_free (gen_ctx, VARR_POP (void_ptr_t, to_free));
  VARR_DESTROY (void_ptr_t, to_free);
  if (collect_bb_stat_p)
    fprintf (stderr, "Overall bbs num = %llu, generated bbs num = %llu\n", overall_bbs_num,
             overall_gen_bbs_num);
#ifndef _WIN32
  pthread_mutex_destroy (&gen_ctx->lazy_gen_lock);
#endif
  gen_free (gen_ctx, gen_ctx);
  *gen_ctx_ptr = NULL;
}

void MIR_set_gen_interface (MIR_context_t ctx, MIR_item_t func_item) {
  if (func_item == NULL) { /* finish setting interfaces */
    target_change_to_direct_calls (ctx);
  } else {
    MIR_gen (ctx, func_item);
  }
}

/* Lazy func generation is done right away. */
static void generate_func_and_redirect (MIR_context_t ctx, MIR_item_t func_item, int full_p) {
  void *addr;

  if (!full_p) {
    addr = load_call_addr_atomic (func_item->u.func);
    if (addr != NULL || !claim_call_addr_generation_atomic (func_item->u.func)) {
      addr = addr == NULL ? wait_for_call_addr_generation (func_item->u.func) : addr;
      if (call_addr_generation_in_progress_p (addr))
        addr = wait_for_call_addr_generation (func_item->u.func);
      gen_assert (addr != NULL);
      _MIR_redirect_thunk (ctx, func_item->addr, addr);
      return;
    }
  }
  generate_func_code (ctx, func_item, full_p);
  if (full_p) return;
  gen_ctx_t gen_ctx = *gen_ctx_loc (ctx);
  create_bb_stubs (gen_ctx);
  (void) get_bb_version (gen_ctx, &((struct bb_stub *) func_item->data)[0], 0, NULL, TRUE, &addr);
  store_call_addr_atomic (func_item->u.func, addr);
  _MIR_redirect_thunk (ctx, func_item->addr, addr);
}

static void lazy_gen_lock (MIR_context_t ctx) {
#ifndef _WIN32
  pthread_mutex_lock (&(*gen_ctx_loc (ctx))->lazy_gen_lock);
#endif
}

static void lazy_gen_unlock (MIR_context_t ctx) {
#ifndef _WIN32
  pthread_mutex_unlock (&(*gen_ctx_loc (ctx))->lazy_gen_lock);
#endif
}

static void *generate_func_and_redirect_to_func_code (MIR_context_t ctx, MIR_item_t func_item) {
  void *code = load_machine_code_atomic (func_item->u.func);

  /* Another thread may have generated it while this one entered the wrapper. */
  if (code != NULL && !machine_code_generation_in_progress_p (code)) return code;
  lazy_gen_lock (ctx);
  generate_func_and_redirect (ctx, func_item, TRUE);
  lazy_gen_unlock (ctx);
  return load_machine_code_atomic (func_item->u.func);
}

void MIR_set_lazy_gen_interface (MIR_context_t ctx, MIR_item_t func_item) {
  void *addr;

  if (func_item == NULL) return;
  addr = _MIR_get_wrapper (ctx, func_item, generate_func_and_redirect_to_func_code);
  _MIR_redirect_thunk (ctx, func_item->addr, addr);
}

static void set_spot2attr (gen_ctx_t gen_ctx, const spot_attr_t *attr) {
  gen_assert (attr->spot != 0 && attr->prop != 0);
  while (VARR_LENGTH (spot_attr_t, spot2attr) <= attr->spot)
    VARR_PUSH (spot_attr_t, spot2attr, *attr);
  VARR_SET (spot_attr_t, spot2attr, attr->spot, *attr);
}

#define FIRST_MEM_SPOT (MAX_HARD_REG + 2)
static int mem_spot_p (uint32_t spot) { return spot >= FIRST_MEM_SPOT; }

static uint32_t mem_nloc2spot (uint32_t nloc) {
  return nloc == 0 ? 0 : nloc + 1 + MAX_HARD_REG + 1;
}

static uint32_t op2spot (MIR_op_t *op_ref) {
  if (op_ref->mode == MIR_OP_VAR) return op_ref->u.var + 1;
  if (op_ref->mode == MIR_OP_VAR_MEM) return mem_nloc2spot (op_ref->u.var_mem.nloc);
  return 0;
}

static void generate_bb_version_machine_code (gen_ctx_t gen_ctx, bb_version_t bb_version) {
  MIR_context_t ctx = gen_ctx->ctx;
  int skip_p;
  bb_stub_t branch_bb_stub, bb_stub = bb_version->bb_stub;
  MIR_insn_t curr_insn, new_insn, next_insn;
  void *addr;
  uint8_t *code;
  size_t code_len, nel;
  uint32_t prop, spot, dest_spot, src_spot, max_spot = 0;
  bitmap_t nonzero_property_spots = temp_bitmap;
  bitmap_iterator_t bi;
  spot_attr_t spot_attr;

  bitmap_clear (nonzero_property_spots);
  DEBUG (2, {
    fprintf (debug_file, "  IN BBStub%llx nonzero properties: ", (long long unsigned) bb_stub);
  });
  for (size_t i = 0; i < bb_version->n_attrs; i++) {
    bitmap_set_bit_p (nonzero_property_spots, bb_version->attrs[i].spot);
    set_spot2attr (gen_ctx, &bb_version->attrs[i]);
    DEBUG (2, {
      if (i != 0) fprintf (debug_file, ", ");
      fprintf (debug_file, "(spot=%u,prop=%u)", (unsigned) bb_version->attrs[i].spot,
               (unsigned) bb_version->attrs[i].prop);
    });
  }
  DEBUG (2, { fprintf (debug_file, "\n"); });
  if (bb_version->n_attrs != 0) max_spot = bb_version->attrs[bb_version->n_attrs - 1].spot;
  VARR_TRUNC (target_bb_version_t, target_succ_bb_versions, 0);
  target_bb_translate_start (gen_ctx);
  for (curr_insn = bb_stub->first_insn;; curr_insn = next_insn) {
    next_insn = DLIST_NEXT (MIR_insn_t, curr_insn);
    if (MIR_any_branch_code_p (curr_insn->code)) break;
    skip_p = FALSE;
    switch (curr_insn->code) {
    case MIR_USE: skip_p = TRUE; break;
    case MIR_PRSET:
      gen_assert (curr_insn->ops[1].mode == MIR_OP_INT || curr_insn->ops[1].mode == MIR_OP_UINT);
      dest_spot = op2spot (&curr_insn->ops[0]);
      if (dest_spot == 0) {
      } else if (curr_insn->ops[1].u.i == 0) { /* ??? aliased */
        bitmap_clear_bit_p (nonzero_property_spots, dest_spot);
      } else {
        bitmap_set_bit_p (nonzero_property_spots, dest_spot);
        spot_attr.spot = dest_spot;
        spot_attr.prop = (uint32_t) curr_insn->ops[1].u.i;
        spot_attr.mem_ref = mem_spot_p (dest_spot) ? &curr_insn->ops[0] : NULL;
        set_spot2attr (gen_ctx, &spot_attr);
      }
      skip_p = TRUE;
      break;
    case MIR_PRBEQ:
    case MIR_PRBNE:
      gen_assert (curr_insn->ops[2].mode == MIR_OP_INT || curr_insn->ops[2].mode == MIR_OP_UINT);
      spot = op2spot (&curr_insn->ops[1]);
      prop = 0;
      if (bitmap_bit_p (nonzero_property_spots, spot)) {
        spot_attr = VARR_GET (spot_attr_t, spot2attr, spot);
        prop = spot_attr.prop;
      }
      if ((curr_insn->code == MIR_PRBEQ && curr_insn->ops[2].u.i != prop)
          || (curr_insn->code == MIR_PRBNE && curr_insn->ops[2].u.i == prop)) {
        DEBUG (2, {
          fprintf (debug_file, "  Remove property insn ");
          MIR_output_insn (ctx, debug_file, curr_insn, curr_func_item->u.func, TRUE);
        });
        MIR_remove_insn (ctx, curr_func_item, curr_insn);
        skip_p = TRUE;
        break;
      } else { /* make unconditional jump */
        new_insn = MIR_new_insn (ctx, MIR_JMP, curr_insn->ops[0]);
        MIR_insert_insn_before (ctx, curr_func_item, curr_insn, new_insn);
        DEBUG (2, {
          fprintf (debug_file, "  Change ");
          MIR_output_insn (ctx, debug_file, curr_insn, curr_func_item->u.func, FALSE);
          fprintf (debug_file, " to ");
          MIR_output_insn (ctx, debug_file, new_insn, curr_func_item->u.func, TRUE);
        });
        MIR_remove_insn (ctx, curr_func_item, curr_insn);
        next_insn = new_insn;
        continue;
      }
    case MIR_MOV:
    case MIR_FMOV:
    case MIR_DMOV:
    case MIR_LDMOV:
      dest_spot = op2spot (&curr_insn->ops[0]);
      src_spot = op2spot (&curr_insn->ops[1]);
      if (src_spot == 0) {
        bitmap_clear_bit_p (nonzero_property_spots, dest_spot);
      } else if (dest_spot == 0) { /* clear attrs of all memory locations */
        if (max_spot >= FIRST_MEM_SPOT)
          bitmap_clear_bit_range_p (nonzero_property_spots, FIRST_MEM_SPOT,
                                    max_spot - FIRST_MEM_SPOT + 1);
      } else if (bitmap_bit_p (nonzero_property_spots, src_spot)) {
        spot_attr = VARR_GET (spot_attr_t, spot2attr, src_spot);
        spot_attr.mem_ref = NULL;
        if (mem_spot_p (dest_spot)) {
          spot_attr_t *spot_attr_addr = VARR_ADDR (spot_attr_t, spot_attrs);
          for (spot = FIRST_MEM_SPOT; spot <= max_spot; spot++)
            if (may_mem_alias_p (gen_ctx, spot_attr_addr[dest_spot].mem_ref,
                                 spot_attr_addr[spot].mem_ref))
              bitmap_clear_bit_p (nonzero_property_spots, spot);
          spot_attr.mem_ref = &curr_insn->ops[0];
        }
        bitmap_set_bit_p (nonzero_property_spots, dest_spot);
        spot_attr.spot = dest_spot;
        set_spot2attr (gen_ctx, &spot_attr);
      }
      break;
    default: break;
    }
    if (!skip_p) {
      if (curr_insn->code != MIR_LADDR) {
        target_bb_insn_translate (gen_ctx, curr_insn, NULL);
      } else {
        VARR_TRUNC (spot_attr_t, spot_attrs, 0);
        FOREACH_BITMAP_BIT (bi, nonzero_property_spots, nel) {
          VARR_PUSH (spot_attr_t, spot_attrs, VARR_GET (spot_attr_t, spot2attr, nel));
        }
        VARR_TRUNC (void_ptr_t, succ_bb_addrs, 0);
        branch_bb_stub = curr_insn->ops[1].u.label->data;
        (void) get_bb_version (gen_ctx, branch_bb_stub,
                               (uint32_t) VARR_LENGTH (spot_attr_t, spot_attrs),
                               VARR_ADDR (spot_attr_t, spot_attrs), FALSE, &addr);
        VARR_PUSH (void_ptr_t, succ_bb_addrs, addr);
        target_bb_insn_translate (gen_ctx, curr_insn, VARR_ADDR (void_ptr_t, succ_bb_addrs));
      }
    }
    if (curr_insn == bb_stub->last_insn) break;
  }
  VARR_TRUNC (spot_attr_t, spot_attrs, 0);
  DEBUG (2, {
    fprintf (debug_file, "  OUT BBStub%llx nonzero properties: ", (long long unsigned) bb_stub);
  });
  FOREACH_BITMAP_BIT (bi, nonzero_property_spots, nel) {
    if (MIR_call_code_p (curr_insn->code) && mem_spot_p ((uint32_t) nel)) break;
    spot_attr = VARR_GET (spot_attr_t, spot2attr, nel);
    DEBUG (2, {
      if (VARR_LENGTH (spot_attr_t, spot_attrs) != 0) fprintf (debug_file, ", ");
      fprintf (debug_file, "(spot=%u,prop=%u)", (unsigned) spot_attr.spot,
               (unsigned) spot_attr.prop);
    });
    VARR_PUSH (spot_attr_t, spot_attrs, spot_attr);
  }
  DEBUG (2, { fprintf (debug_file, "\n"); });
  VARR_TRUNC (void_ptr_t, succ_bb_addrs, 0);
  if (curr_insn->code == MIR_JMPI) {
    target_bb_insn_translate (gen_ctx, curr_insn, NULL);
  } else if (curr_insn->code == MIR_SWITCH) {
    for (size_t i = 1; i < curr_insn->nops; i++) {
      branch_bb_stub = curr_insn->ops[i].u.label->data;
      (void) get_bb_version (gen_ctx, branch_bb_stub,
                             (uint32_t) VARR_LENGTH (spot_attr_t, spot_attrs),
                             VARR_ADDR (spot_attr_t, spot_attrs), FALSE, &addr);
      VARR_PUSH (void_ptr_t, succ_bb_addrs, addr);
    }
    target_bb_insn_translate (gen_ctx, curr_insn, VARR_ADDR (void_ptr_t, succ_bb_addrs));
  } else if (MIR_branch_code_p (curr_insn->code)) {  // ??? generate branch
    branch_bb_stub = curr_insn->ops[0].u.label->data;
    (void) get_bb_version (gen_ctx, branch_bb_stub,
                           (uint32_t) VARR_LENGTH (spot_attr_t, spot_attrs),
                           VARR_ADDR (spot_attr_t, spot_attrs), FALSE, &addr);
    VARR_PUSH (void_ptr_t, succ_bb_addrs, addr);
    target_bb_insn_translate (gen_ctx, curr_insn, VARR_ADDR (void_ptr_t, succ_bb_addrs));
  }
  if (curr_insn->code != MIR_JMP && curr_insn->code != MIR_JMPI && curr_insn->code != MIR_SWITCH
      && curr_insn->code != MIR_RET && curr_insn->code != MIR_JRET) {
    VARR_TRUNC (void_ptr_t, succ_bb_addrs, 0);
    (void) get_bb_version (gen_ctx, bb_stub + 1, (uint32_t) VARR_LENGTH (spot_attr_t, spot_attrs),
                           VARR_ADDR (spot_attr_t, spot_attrs), FALSE, &addr);
    VARR_PUSH (void_ptr_t, succ_bb_addrs, addr);
    target_output_jump (gen_ctx, VARR_ADDR (void_ptr_t, succ_bb_addrs));
  }
  code = target_bb_translate_finish (gen_ctx, &code_len);
  addr = _MIR_publish_code (ctx, code, code_len);
  target_bb_rebase (gen_ctx, addr);
  target_setup_succ_bb_version_data (gen_ctx, addr);
  DEBUG (1, {
    _MIR_dump_code (NULL, addr, code_len);
    fprintf (debug_file, "BBStub%llx code size = %lu:\n", (unsigned long long) bb_stub,
             (unsigned long) code_len);
  });
  target_redirect_bb_origin_branch (gen_ctx, &bb_version->target_data, addr);
  _MIR_replace_bb_thunk (ctx, bb_version->addr, addr);
  bb_version->addr = addr;
  overall_gen_bbs_num++;
  bb_version->machine_code = addr;
}

static void *bb_version_generator (gen_ctx_t gen_ctx, bb_version_t bb_version) {
  lazy_gen_lock (gen_ctx->ctx);
  if (bb_version->machine_code == NULL) generate_bb_version_machine_code (gen_ctx, bb_version);
  lazy_gen_unlock (gen_ctx->ctx);
  return bb_version->machine_code;
}

/* attrs ignored ??? implement versions */
static void *generate_func_and_redirect_to_bb_gen (MIR_context_t ctx, MIR_item_t func_item) {
  lazy_gen_lock (ctx);
  generate_func_and_redirect (ctx, func_item, FALSE);
  lazy_gen_unlock (ctx);
  return func_item->addr;
}

void MIR_set_lazy_bb_gen_interface (MIR_context_t ctx, MIR_item_t func_item) {
  void *addr;

  if (func_item == NULL) return; /* finish setting interfaces */
  addr = _MIR_get_wrapper (ctx, func_item, generate_func_and_redirect_to_bb_gen);
  _MIR_redirect_thunk (ctx, func_item->addr, addr);
}

/* Local Variables:                */
/* mode: c                         */
/* page-delimiter: "/\\* New Page" */
/* End:                            */
