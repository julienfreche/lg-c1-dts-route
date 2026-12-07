// SPDX-License-Identifier: GPL-2.0-only
/*
 * dts_route: DTS-HD (and optionally DTS core) from HDMI to eARC on the LG C1, in the kernel.
 * Target: LG OLED C1, firmware 03.53.45, kernel 4.4.84-229.kcl4tv.6 (arm64). Nothing else.
 * Design: docs/DESIGN.md ("translate low"). Replaces lg-hdmi-dts's
 * kmsg watcher for DTS-HD; the lg-hdmi-dts binary patches (EDID, ahdmi deferral) stay.
 *
 * One always-on mode (DESIGN.md section 6, 2026-12-07): every A1 / A2 reading is classified on its own, so the route
 * follows the title without a manual switch: 202 (203 if hra=1) at 192 kHz -> DTS-HD route (MA and DTS:X);
 * 4 at 48 kHz -> core route (core=1 and es_label=1 are the defaults since then); anything else -> no route.
 * The old DTS-HD-only setting is core=0 es_label=0 (`dts_route_tv.sh on hd`; plain DTS then plays nothing,
 * TV 2026-12-07). Read back: route (0 none, 1 DTS-HD, 2 core), hd_starts, core_starts.
 *
 * Hooks (BRK with resume slots, the earc_route mechanism; all inert unless enabled=1):
 *   A1 decoder_hdmi_audiomode_get+0x40  HDMI type 202 (DTS-HD; 203 too if hra=1) at 192 kHz on
 *      `port` is reported as 0x3f8 (UNKNOWN_MAT), so userspace reads AHDMI 0x15 and runs the stock
 *      TrueHD/HBR flow (MAT decoder, ch 8, ct 6). Marks the DTS-HD route active and wakes W.
 *      core=1 (default): type 4 (DTS) at 48 kHz is reported as 2 (PCM): PCM bypass; with es_label=1
 *      (default) the eARC label is CS 06 (compressed), which the eARC receiver decodes as DTS (TV 2026-12-05 / 12-07).
 *      Any other type on the port ends the route.
 *   A2 decoder_config+0x638             same translation on decoder_config's own reading, so
 *      the DSP gets param 0x23 (HDMI_IN raw HBR, mode 7) as with a forced 0x3f8.
 *      hd_lead_ms (default 450; 0 = off): after a PCM reading, A1 reports a DTS-HD reading as NO_AUDIO
 *      until hd_lead_ms after the NO_AUDIO / DTS-HD run began, so lg-hdmi-dts's ahdmi deferral (which
 *      hides a PCM -> NO_AUDIO edge for ~6 polls, ~300 ms) has let the NO_AUDIO through and the PCM
 *      decoder is closed before 0x15 arrives; userspace ignores a direct PCM -> 0x15 change (TV 2026-12-05
 *      5b phase 1 / 5d: 0x15 came 200 / 250 ms after NO_AUDIO, no decoder was opened).
 *   B1 sndout_earc_output_type+0        st 2 writes: DTS-HD active and ct 1/2 (or ct 6 with mo 1) ->
 *      ct b1_hd_ct (6) and, with b1_mo0=1 (default), mo 0: libumi's own verdict on a DTS-HD stream, 1.5 s
 *      after decoder_start, is st 2 ct 1 mo 1 (PCM, mixing); with mo 1 _select_earc_use_encoded_output
 *      returns MAT encode (6) of the mixer, not BYPASS (5). ct 6 mo 0 is what libumi writes for TrueHD,
 *      equal to the stored state, so sndout_earc_output_type does not reconnect the output at all.
 *      DTS core active and ct 1 -> ct 2. Otherwise, while `hold` is set (earc_early.sh, a Dolby start),
 *      an st 2 / ct 1 write is ignored: the handler returns 0 without running (earc_hold, merged here,
 *      so earc_hold.ko is no longer loaded; `hold` works with enabled=0 too).
 *   hd_hold_ms (default 0 = off): within that long of the last real DTS-HD reading, NO_AUDIO or DTS-HD
 *      at another Fs (HDMI link reset) keeps the route; DTS-HD is still reported as 0x3f8.
 *   C1 MIXED_IP_AUDIO_SetEarcOutputFormat+0  core active and es_label=1 (default): format 0 -> 1 (ES label,
 *      CS 06; TV-verified for core on 2026-12-05 and 2026-12-07).
 *   E1 AUDIO_SetIecOutEncodedType+0  DTS-HD active (fresh), output 3: encoded type -> e1_type (0 = off, the
 *      default since the 2026-12-05 desk analysis). Harmful: sndout_connect_output picks the output device
 *      (eren1 bypass or mas0 mixer) BEFORE it calls SetIecOutEncodedType, so 5 on a mas0 connect gives a
 *      stopped eARC output (TV 5c). Kept for experiments only. b1_hd_ct (default 6; 0 = leave) is B1's ct.
 * Worker W (kernel thread, process context): 150 ms after the DTS-HD start and then every 200 ms
 * for up to 3 s, the same commands and guards as lg-hdmi-dts's unblock / start_inputctrl, through
 * the /proc/aaudio cmd files (the IMC path the watcher uses):
 *   HDMI_IN_0 state 2, port, drop flag 2  -> "0x43040008 1 0x100" to dsp0/HDMI_IN_0/cmd
 *   INCTRL_11 input 0x100, state 1 or 3   -> "0x52040004 <hz>", "0x53030004 0", "0x10010000"
 *             state 2, mute 1             -> "0x53030004 0"
 * until HDMI_IN drop flag 1 and INCTRL state 2 unmuted. TrueHD (16), MAT (17), DD (3), DD+ (14/15)
 * and PCM never match, so nothing is touched on Dolby or PCM.
 *
 * Safety: each function is found by kallsyms name, must have the measured size and shape
 * (shape.h, sites.h), each hooked word must be the stock word at the pinned 03.53.45 address,
 * else the load is refused. Refused too if earc_hold is loaded or any earc_route / earc_hold site
 * is patched (their functions' shapes change). Patching goes through aarch64_insn_patch_text.
 * No exit function: 4.4's brk_handler walks break hooks outside RCU and the resume slots live in
 * module text, so rmmod is refused; off = enabled=0, removal = reboot. dry=1 runs every check,
 * writes nothing and fails the load on purpose. BRK immediate 0xd75 (earc_route uses 0x4c31).
 *
 * Module ABI (struct module 0x300, init 0x158, exit 0x2d8, vermagic, no MODVERSIONS) as earc_route's
 * platform/linux-4.4.h, checked against a stock module of this kernel by build.sh. BRK / resume-slot / shape machinery after Mokto/earc_route (b79610b,
 * GPL-2.0-only, itself from dts_restore_plus webos25/kmod and Glasshouse native-route.c).
 *
 *   insmod dts_route.ko dry=1        checks only (dmesg verdict), load fails on purpose
 *   insmod dts_route.ko              arm, enabled=0
 *   echo 1 > /sys/module/dts_route/parameters/enabled
 */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;
typedef long s64;
typedef int s32;
struct earc_code { u64 address; const u32 *words; u32 count; };
#include "shape.h"
#include "sites.h"

#define VERMAGIC "4.4.84 SMP preempt mod_unload aarch64"
#define MOD_SIZE 0x300
#define MOD_INIT 0x158
#define MOD_EXIT 0x2d8
#define PFX "dts_route: "
#define KERN_ERR_ "\0013"
#define KERN_WARN_ "\0014"
#define KERN_INFO_ "\0016"

/* Direct imports: each is exported by this kernel (__ksymtab_<name>, checked by build.sh). The
 * signatures are 4.4 upstream: kernel_read(file, offset, buf, count) (fs/exec.c), kernel_write(
 * file, buf, count, pos) (fs/splice.c); both set KERNEL_DS themselves. */
extern int printk(const char *fmt, ...);
extern unsigned long kallsyms_lookup_name(const char *name);
extern int param_set_uint(const char *val, const void *kp);
extern int param_get_uint(char *buf, const void *kp);
extern void get_online_cpus(void);
extern void put_online_cpus(void);
extern void *filp_open(const char *filename, int flags, unsigned short mode);
extern int filp_close(void *file, void *owner);
extern int kernel_read(void *file, long long offset, char *addr, unsigned long count);
extern long kernel_write(void *file, const char *buf, unsigned long count, long long pos);
extern void *kthread_create_on_node(int (*fn)(void *data), void *data, int node, const char *namefmt, ...);
extern int wake_up_process(void *task);
extern unsigned long msleep_interruptible(unsigned int msecs);
extern u64 ktime_get_mono_fast_ns(void);   /* NMI-safe: callable from the BRK handler */

/* ---- module ABI ---- */
struct target_module {
    u8 prefix[24];
    char name[56];
    u8 before_init[MOD_INIT - 80];
    int (*init)(void);
    u8 before_exit[MOD_EXIT - MOD_INIT - 8];
    void (*exit)(void);
    u8 suffix[MOD_SIZE - MOD_EXIT - 8];
};
_Static_assert(sizeof(struct target_module) == MOD_SIZE, "module size");
_Static_assert(__builtin_offsetof(struct target_module, init) == MOD_INIT, "init");
_Static_assert(__builtin_offsetof(struct target_module, exit) == MOD_EXIT, "exit");

static int dr_init(void);
/* no exit: the kernel then refuses rmmod (see above) */
struct target_module __this_module
    __attribute__((section(".gnu.linkonce.this_module"), aligned(64), used)) = {.name = "dts_route", .init = dr_init};

struct param_ops { u32 flags; int (*set)(const char *, const void *); int (*get)(char *, const void *); void (*free)(void *); };
struct param { const char *name; struct target_module *mod; const struct param_ops *ops; unsigned short perm; signed char level; u8 flags; void *arg; };
_Static_assert(sizeof(struct param_ops) == 32, "ops");
_Static_assert(sizeof(struct param) == 40, "param");
static const struct param_ops uint_ops = {0, param_set_uint, param_get_uint, 0};

/* knobs */
static u32 dr_enabled;          /* runtime switch; 0 = every hook passes through */
static u32 dr_port = 3;         /* HAL HDMI port (3 = HDMI 1, lg-hdmi-dts PORTS) */
static u32 dr_hra;              /* also translate 203 */
static u32 dr_core = 1;         /* DTS core: 4 @ 48k -> 2 (PCM bypass) + B1 ct 2; default on (one mode, DESIGN.md 6) */
static u32 dr_es_label = 1;     /* C1: eARC format ES (CS 06) while core is active; default on (DESIGN.md 6) */
static u32 dr_e1_type;          /* E1: IEC output 3 encoded type while DTS-HD is active; 0 = off (default) */
static u32 dr_b1_hd_ct = 6;     /* B1: ct for st 2 ct 1/2 writes while DTS-HD is active; 0 = leave as written */
static u32 dr_b1_mo0 = 1;       /* B1: DTS-HD rewrites also write mo (mixing) 0, as libumi does for TrueHD */
static u32 dr_hd_lead_ms = 450; /* A1: DTS-HD right after PCM is reported as NO_AUDIO this long (ahdmi deferral) */
static u32 dr_hz = 192000;      /* INCTRL rate for the DTS-HD start */
static u32 dr_debug = 1;        /* 0 quiet, 1 transitions + worker, 2 + every matching hook hit */
static u32 dr_fresh_ms = 2000;  /* B1 / C1 act only this long after the newest DTS reading; 0 = no limit */
static u32 dr_hd_hold_ms;       /* DTS-HD survives NO_AUDIO / DTS-HD at another Fs this long (link reset); 0 = off */
static u32 dr_hold;             /* earc_hold's switch (earc_early.sh): ignore st 2 / ct 1 writes; independent of enabled */
static u32 dr_dry;              /* checks only; the load fails on purpose */
/* state and counters (read-only) */
static u32 dr_armed;            /* 1 armed; 2 partial patch (inert for good); 0 not armed */
static u32 dr_worker;           /* 1 if the worker thread runs */
static u32 dr_hd_active, dr_core_active;
static u32 dr_route;            /* the newest published verdict: 0 none, 1 DTS-HD, 2 core (= K_*) */
static u32 dr_hits, dr_a1_hits, dr_a2_hits, dr_translations, dr_b1_rewrites, dr_c1_rewrites, dr_e1_rewrites;
static u32 dr_stale_drops, dr_b1_stale, dr_w_aborts, dr_holdovers, dr_ignored, dr_leads;
static u32 dr_unblocks, dr_starts, dr_w_rounds, dr_w_errors;
/* hook -> worker. Route state = one word, (ticket << 32) | kind, written only by dr_publish:
 * every reading takes a ticket when its hook runs, and a reading publishes only if no later
 * ticket has already published, so two readers racing around a format change cannot leave an
 * older reading's verdict behind. dr_dts_ns = time of the newest published DTS reading. */
enum { K_NONE, K_HD, K_CORE };
static u32 dr_ticket;
static u64 dr_state;
static u64 dr_dts_ns;
static u32 dr_hd_seq, dr_core_seq, dr_last_type, dr_last_fs;
/* A1 lead: start of the current run of NO_AUDIO / DTS-HD readings, and the last non-NO_AUDIO type A1 reported */
static u64 dr_run_ns;
static u32 dr_prev_rep;

static const struct param params[] __attribute__((section("__param"), aligned(8), used)) = {
    {"enabled", &__this_module, &uint_ops, 0644, -1, 0, &dr_enabled},
    {"port", &__this_module, &uint_ops, 0644, -1, 0, &dr_port},
    {"hra", &__this_module, &uint_ops, 0644, -1, 0, &dr_hra},
    {"core", &__this_module, &uint_ops, 0644, -1, 0, &dr_core},
    {"es_label", &__this_module, &uint_ops, 0644, -1, 0, &dr_es_label},
    {"e1_type", &__this_module, &uint_ops, 0644, -1, 0, &dr_e1_type},
    {"b1_hd_ct", &__this_module, &uint_ops, 0644, -1, 0, &dr_b1_hd_ct},
    {"b1_mo0", &__this_module, &uint_ops, 0644, -1, 0, &dr_b1_mo0},
    {"hd_lead_ms", &__this_module, &uint_ops, 0644, -1, 0, &dr_hd_lead_ms},
    {"hz", &__this_module, &uint_ops, 0644, -1, 0, &dr_hz},
    {"debug", &__this_module, &uint_ops, 0644, -1, 0, &dr_debug},
    {"fresh_ms", &__this_module, &uint_ops, 0644, -1, 0, &dr_fresh_ms},
    {"hd_hold_ms", &__this_module, &uint_ops, 0644, -1, 0, &dr_hd_hold_ms},
    {"hold", &__this_module, &uint_ops, 0644, -1, 0, &dr_hold},
    {"dry", &__this_module, &uint_ops, 0444, -1, 0, &dr_dry},
    {"armed", &__this_module, &uint_ops, 0444, -1, 0, &dr_armed},
    {"worker", &__this_module, &uint_ops, 0444, -1, 0, &dr_worker},
    {"hd_active", &__this_module, &uint_ops, 0444, -1, 0, &dr_hd_active},
    {"core_active", &__this_module, &uint_ops, 0444, -1, 0, &dr_core_active},
    {"route", &__this_module, &uint_ops, 0444, -1, 0, &dr_route},
    {"hd_starts", &__this_module, &uint_ops, 0444, -1, 0, &dr_hd_seq},
    {"core_starts", &__this_module, &uint_ops, 0444, -1, 0, &dr_core_seq},
    {"hits", &__this_module, &uint_ops, 0444, -1, 0, &dr_hits},
    {"a1_hits", &__this_module, &uint_ops, 0444, -1, 0, &dr_a1_hits},
    {"a2_hits", &__this_module, &uint_ops, 0444, -1, 0, &dr_a2_hits},
    {"translations", &__this_module, &uint_ops, 0444, -1, 0, &dr_translations},
    {"b1_rewrites", &__this_module, &uint_ops, 0444, -1, 0, &dr_b1_rewrites},
    {"c1_rewrites", &__this_module, &uint_ops, 0444, -1, 0, &dr_c1_rewrites},
    {"e1_rewrites", &__this_module, &uint_ops, 0444, -1, 0, &dr_e1_rewrites},
    {"unblocks", &__this_module, &uint_ops, 0444, -1, 0, &dr_unblocks},
    {"starts", &__this_module, &uint_ops, 0444, -1, 0, &dr_starts},
    {"w_rounds", &__this_module, &uint_ops, 0444, -1, 0, &dr_w_rounds},
    {"w_errors", &__this_module, &uint_ops, 0444, -1, 0, &dr_w_errors},
    {"w_aborts", &__this_module, &uint_ops, 0444, -1, 0, &dr_w_aborts},
    {"stale_drops", &__this_module, &uint_ops, 0444, -1, 0, &dr_stale_drops},
    {"b1_stale", &__this_module, &uint_ops, 0444, -1, 0, &dr_b1_stale},
    {"holdovers", &__this_module, &uint_ops, 0444, -1, 0, &dr_holdovers},
    {"ignored", &__this_module, &uint_ops, 0444, -1, 0, &dr_ignored},
    {"leads", &__this_module, &uint_ops, 0444, -1, 0, &dr_leads},
    {"last_type", &__this_module, &uint_ops, 0444, -1, 0, &dr_last_type},
    {"last_fs", &__this_module, &uint_ops, 0444, -1, 0, &dr_last_fs},
};

static const char mi_license[] __attribute__((section(".modinfo"), used)) = "license=GPL";
static const char mi_vermagic[] __attribute__((section(".modinfo"), used)) = "vermagic=" VERMAGIC;
static const char mi_desc[] __attribute__((section(".modinfo"), used)) =
    "description=LG C1 03.53.45: route DTS-HD and DTS core from HDMI to eARC, chosen per stream (RAM only)";
__asm__(".pushsection .plt,\"ax\",%progbits\n.byte 0\n.popsection\n"
        ".pushsection .init.plt,\"a\",%progbits\n.byte 0\n.popsection\n");

#define LOAD(v) __atomic_load_n(&(v), __ATOMIC_RELAXED)
#define STORE(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELAXED)
#define INC(v) __atomic_add_fetch(&(v), 1, __ATOMIC_RELAXED)

/* ---- HDMI types (LX_HDMI_AUDIO_*) ---- */
#define T_NO_AUDIO 1
#define T_PCM 2
#define T_DTS 4
#define T_DTS_HD 202
#define T_DTS_HRA 203
#define T_UNKNOWN_MAT 0x3f8

/* ---- BRK machinery ---- */
#define DR_BRK_IMM 0xd75U
#define DR_BRK_INSN (0xd4200000U | (DR_BRK_IMM << 5))
#define DR_BRK_ESR (0xf2000000U | DR_BRK_IMM)
#define EARC_ROUTE_BRK_INSN (0xd4200000U | (0x4c31U << 5))

/* x0..x30, sp, pc, pstate: the user_pt_regs prefix of 4.4's pt_regs */
struct target_pt_regs { u64 regs[31]; u64 sp; u64 pc; u64 pstate; };
_Static_assert(__builtin_offsetof(struct target_pt_regs, pc) == 256, "pt_regs pc");

/* struct break_hook {list_head; u32 esr_val; u32 esr_mask; fn} (brk_handler's shape pins it) */
struct target_break_hook {
    void *next, *prev;
    u32 esr, esr_mask;
    int (*fn)(struct target_pt_regs *, unsigned int);
};
_Static_assert(sizeof(struct target_break_hook) == 32, "break_hook size");

/* Per hook: the replaced instruction, then B back to site + 4. UDF until filled at load. */
_Static_assert(HOOK_COUNT == 5, "slot count");
__asm__(".pushsection .text,\"ax\",%progbits\n.balign 8\ndr_slots:\n.fill 10, 4, 0\n.popsection\n");
extern u32 dr_slots[HOOK_COUNT][2];

static struct earc_code dr_fns[EF_COUNT];
static u64 dr_sites[HOOK_COUNT];

/* The replaced instruction runs from a slot in module text, so it must not be PC-relative. */
#define RELOCATABLE(word) \
    (((word) & 0x1f000000U) != 0x10000000U && ((word) & 0x3b000000U) != 0x18000000U && \
     ((word) & 0x7c000000U) != 0x14000000U && ((word) & 0xff000010U) != 0x54000000U && \
     ((word) & 0x7e000000U) != 0x34000000U && ((word) & 0x7e000000U) != 0x36000000U && \
     ((word) & 0xfe000000U) != 0xd6000000U && ((word) & 0xff000000U) != 0xd4000000U)

static int dr_is_hd(u32 type)
{
    return type == T_DTS_HD || (type == T_DTS_HRA && LOAD(dr_hra));
}

/* Publish one reading's verdict unless a later reading (higher ticket) already did. `refresh`:
 * a DTS reading that restarts the fresh_ms / hd_hold_ms clocks (not a hold-over). Returns the
 * kind it replaced, or -1 if this reading was stale and dropped. Lock-free (exclusive-load /
 * store-conditional loop): safe in the BRK handler and on several CPUs at once. */
static int dr_publish(u32 ticket, u32 kind, int refresh)
{
    u64 old = __atomic_load_n(&dr_state, __ATOMIC_ACQUIRE), new = ((u64)ticket << 32) | kind;
    do {
        if ((s32)(ticket - (u32)(old >> 32)) <= 0) {
            INC(dr_stale_drops);
            return -1;
        }
    } while (!__atomic_compare_exchange_n(&dr_state, &old, new, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    if (kind != K_NONE && refresh)
        __atomic_store_n(&dr_dts_ns, ktime_get_mono_fast_ns(), __ATOMIC_RELEASE);
    STORE(dr_hd_active, kind == K_HD);
    STORE(dr_core_active, kind == K_CORE);
    STORE(dr_route, kind);
    if (kind == K_HD && (old & 3) != K_HD)
        INC(dr_hd_seq);
    if (kind == K_CORE && (old & 3) != K_CORE)
        INC(dr_core_seq);
    return (int)(old & 3);
}

/* The route kind as the newest reading left it (W: its own status guards cover staleness). */
static u32 dr_kind_raw(void)
{
    return (u32)(__atomic_load_n(&dr_state, __ATOMIC_ACQUIRE) & 3);
}

/* The route kind for B1 / C1: K_NONE if the newest DTS reading is older than fresh_ms. Catches a
 * source change no A1 / A2 reading reports (HDMI -> TV app): no reading on the port, no clear. */
static u32 dr_kind_fresh(void)
{
    u32 kind = dr_kind_raw(), ms = LOAD(dr_fresh_ms);
    if (kind == K_NONE || !ms)
        return kind;
    if (ktime_get_mono_fast_ns() - __atomic_load_n(&dr_dts_ns, __ATOMIC_ACQUIRE) > (u64)ms * 1000000UL)
        return K_NONE;
    return kind;
}

/* A1 and A2: one reading of (port, type, Fs); translate in place and publish the verdict.
 * A1 (the HAL poll) is only trusted for `port`. A2 (decoder_config's HDMI branch: a decoder is
 * being set up) is trusted for any port: a decoder for another port, or for a non-DTS type on
 * ours, ends the route before the output is connected (B1 comes after decoder_config). */
static void dr_translate(u32 port, u32 *type, u32 fs, int a1)
{
    u32 t = *type, kind = K_NONE, ticket, hold_ms, lead_ms, prev;
    u64 now;
    int was, refresh = 1;
    if (port != LOAD(dr_port)) {
        if (!a1)
            dr_publish(INC(dr_ticket), K_NONE, 1);
        return;
    }
    ticket = INC(dr_ticket);
    now = ktime_get_mono_fast_ns();
    if (a1) {
        prev = LOAD(dr_last_type);
        if ((t == T_NO_AUDIO || dr_is_hd(t)) && !(prev == T_NO_AUDIO || dr_is_hd(prev)))
            __atomic_store_n(&dr_run_ns, now, __ATOMIC_RELAXED);
        STORE(dr_last_type, t);
        STORE(dr_last_fs, fs);
    }
    if (dr_is_hd(t) && fs == 192000 && a1 && (lead_ms = LOAD(dr_hd_lead_ms)) && LOAD(dr_prev_rep) == T_PCM &&
        dr_kind_raw() != K_HD && now - __atomic_load_n(&dr_run_ns, __ATOMIC_RELAXED) < (u64)lead_ms * 1000000UL) {
        /* lead: userspace last saw PCM, and lg-hdmi-dts's ahdmi deferral swallows a PCM -> NO_AUDIO edge for ~6
         * polls; a 0x15 reading inside that window reaches userspace as PCM -> 0x15, which reopens no decoder
         * (TV 5b phase 1, 5d). Keep reporting NO_AUDIO until the deferral has let it through (decoder closed). */
        *type = T_NO_AUDIO;
        INC(dr_leads);
    } else if (dr_is_hd(t) && fs == 192000) {
        *type = T_UNKNOWN_MAT;
        kind = K_HD;
    } else if (t == T_DTS && fs == 48000 && LOAD(dr_core)) {
        *type = T_PCM;
        kind = K_CORE;
    } else if ((hold_ms = LOAD(dr_hd_hold_ms)) && (t == T_NO_AUDIO || dr_is_hd(t)) && dr_kind_raw() == K_HD &&
               ktime_get_mono_fast_ns() - __atomic_load_n(&dr_dts_ns, __ATOMIC_ACQUIRE) <= (u64)hold_ms * 1000000UL) {
        /* hold-over (link reset: NO_AUDIO, or DTS-HD before Fs is back): the route stays DTS-HD, DTS-HD is still
         * reported as 0x3f8 so userspace stays on the MAT flow; the clock is not restarted, so it ends hd_hold_ms
         * after the last real DTS-HD reading */
        if (t != T_NO_AUDIO)
            *type = T_UNKNOWN_MAT;
        kind = K_HD;
        refresh = 0;
        INC(dr_holdovers);
    }
    if (a1 && *type != T_NO_AUDIO)
        STORE(dr_prev_rep, *type);
    if (kind != K_NONE && refresh)
        INC(dr_translations);
    was = dr_publish(ticket, kind, refresh);
    if (LOAD(dr_debug) >= 2 && (*type != t || !refresh || (was > 0 && kind == K_NONE)))
        printk(KERN_INFO_ PFX "%s port %u type %u Fs %u -> %u%s%s\n", a1 ? "A1" : "A2", port, t, fs, *type,
               refresh ? (*type == T_NO_AUDIO && t != T_NO_AUDIO ? " (lead)" : "") : " (hold-over)",
               was < 0 ? " (stale verdict dropped)" : "");
}

/* Returns 1 when the hooked function must return 0 at once without running (B1 hold), else 0. */
static int dr_apply(unsigned int hook, struct target_pt_regs *regs)
{
    u64 x1, oct, omo;
    u32 kind, e1, ct;
    switch (hook) {
    case HOOK_A1:
        INC(dr_a1_hits);
        if (LOAD(dr_enabled))
            dr_translate((u32)regs->regs[22], (u32 *)(regs->sp + 0x9c), *(u32 *)(regs->sp + 0xa0), 1);
        break;
    case HOOK_A2:
        INC(dr_a2_hits);
        if (LOAD(dr_enabled))
            /* port = w28 (callee-saved; decoder_config's link, stored at +0x630 and passed to GetAudioInfo, which
             * overwrites [sp+0x128] with its own field: TV 2026-12-05, A2 saw another port and ended every route) */
            dr_translate((u32)regs->regs[28], (u32 *)(regs->sp + 0x12c), *(u32 *)(regs->sp + 0x130), 0);
        break;
    case HOOK_B1:
        x1 = regs->regs[1];
        if (!x1 || *(u64 *)(x1 + 0x48) != 2)
            break;
        kind = LOAD(dr_enabled) ? dr_kind_fresh() : K_NONE;
        if (LOAD(dr_enabled) && kind == K_NONE && dr_kind_raw() != K_NONE)
            INC(dr_b1_stale);
        oct = *(u64 *)(x1 + 0x50);
        omo = *(u64 *)(x1 + 0x68);
        if (kind == K_HD && (ct = LOAD(dr_b1_hd_ct)) &&
            (oct == 1 || oct == 2 || (oct == ct && omo != 0 && LOAD(dr_b1_mo0)))) {
            /* +0x50 ct, +0x68 mo (mixing): the handler loads st..mo from +0x48..+0x68 after this hook */
            *(u64 *)(x1 + 0x50) = ct;
            if (LOAD(dr_b1_mo0))
                *(u64 *)(x1 + 0x68) = 0;
            if (LOAD(dr_debug) >= 1)
                printk(KERN_INFO_ PFX "B1 ct %lu mo %lu -> ct %u mo %lu (DTS-HD)\n", oct, omo, ct, *(u64 *)(x1 + 0x68));
            INC(dr_b1_rewrites);
        } else if (kind == K_CORE && *(u64 *)(x1 + 0x50) == 1) {
            if (LOAD(dr_debug) >= 2)
                printk(KERN_INFO_ PFX "B1 ct 1 -> 2 (DTS core)\n");
            *(u64 *)(x1 + 0x50) = 2;
            INC(dr_b1_rewrites);
        } else if (LOAD(dr_hold) && *(u64 *)(x1 + 0x50) == 1) {
            /* earc_hold, merged: while earc_early.sh holds a Dolby start, libumi's pass-through -> PCM write is
             * ignored (the handler returns 0 without running), so the eARC does not flap */
            INC(dr_ignored);
            return 1;
        }
        break;
    case HOOK_C1:
        if (LOAD(dr_enabled) && LOAD(dr_es_label) && dr_kind_fresh() == K_CORE && (u32)regs->regs[0] == 0) {
            regs->regs[0] = 1;
            INC(dr_c1_rewrites);
        }
        break;
    case HOOK_E1:
        e1 = LOAD(dr_e1_type);
        if (e1 && e1 <= 7 && LOAD(dr_enabled) && (u32)regs->regs[0] == 3 && (u32)regs->regs[1] != e1 &&
            dr_kind_fresh() == K_HD) {
            if (LOAD(dr_debug) >= 1)
                printk(KERN_INFO_ PFX "E1 IEC out 3 encoded type %u -> %u (DTS-HD)\n", (u32)regs->regs[1], e1);
            regs->regs[1] = e1;
            INC(dr_e1_rewrites);
        }
        break;
    }
    return 0;
}

/* BRK exception context: reads and writes the saved registers, the hooked function's stack
 * frame and the ALSA request only; no locks, no allocation. */
static int dr_break(struct target_pt_regs *regs, unsigned int esr)
{
    unsigned int index;
    if (!regs || esr != DR_BRK_ESR || (regs->pstate & 15) != 5)
        return 1;
    for (index = 0; index < HOOK_COUNT; index++) {
        if (regs->pc != dr_sites[index])
            continue;
        INC(dr_hits);
        if (LOAD(dr_armed) == 1 && dr_apply(index, regs)) {
            /* only B1, at its first instruction (nothing pushed yet): return 0 to the caller */
            regs->regs[0] = 0;
            regs->pc = regs->regs[30];
            return 0;
        }
        regs->pc = (u64)dr_slots[index];
        return 0;
    }
    return 1;
}

static struct target_break_hook dr_hook = {.esr = DR_BRK_ESR, .esr_mask = ~0U, .fn = dr_break};

/* ---- worker ---- */
#define HDMI_STATUS "/proc/aaudio/module/HDMI_IN_0/status"
#define INCTRL_STATUS "/proc/aaudio/module/INCTRL_11/status"
#define HDMI_CMD "/proc/aaudio/processors/dsp0/HDMI_IN_0/cmd"
#define INCTRL_CMD "/proc/aaudio/processors/dsp1/INCTRL_11/cmd"
#define O_RDONLY_ 0
#define O_WRONLY_ 1
#define IS_ERR_(p) ((u64)(p) >= (u64)-4095)

static char dr_buf[4096];

static int dr_read_status(const char *path)
{
    void *file = filp_open(path, O_RDONLY_, 0);
    long long off = 0;
    int n;
    if (!file || IS_ERR_(file))
        return -1;
    while (off < (long long)sizeof dr_buf - 1 &&
           (n = kernel_read(file, off, dr_buf + off, sizeof dr_buf - 1 - (unsigned long)off)) > 0)
        off += n;
    filp_close(file, 0);
    dr_buf[off] = 0;
    return (int)off;
}

static int dr_write_cmd(const char *path, const char *cmd)
{
    void *file = filp_open(path, O_WRONLY_, 0);
    unsigned long len = 0;
    long r;
    if (!file || IS_ERR_(file)) {
        INC(dr_w_errors);
        printk(KERN_WARN_ PFX "W: cannot open %s (%ld)\n", path, (long)file);
        return -1;
    }
    while (cmd[len])
        len++;
    r = kernel_write(file, cmd, len, 0);
    filp_close(file, 0);
    if (dr_debug)
        printk(KERN_INFO_ PFX "W: %s <- %.*s (%ld)\n", path, (int)len - 1, cmd, r);
    if (r != (long)len) {
        INC(dr_w_errors);
        return -1;
    }
    return 0;
}

/* "= <key><spaces>: <value>" lines of the /proc/aaudio status files; the first exact key wins.
 * Returns the value as a number (0x hex or decimal) or -1 if the key is missing. */
static long dr_field(const char *key)
{
    const char *p = dr_buf;
    while (*p) {
        if (p[0] == '=' && p[1] == ' ') {
            const char *q = p + 2, *k = key;
            while (*k && *q == *k) { q++; k++; }
            if (!*k) {
                while (*q == ' ')
                    q++;
                if (*q == ':') {
                    long v = 0;
                    int base = 10, digits = 0;
                    q++;
                    while (*q == ' ')
                        q++;
                    if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) { base = 16; q += 2; }
                    for (;; q++, digits++) {
                        int d = *q >= '0' && *q <= '9' ? *q - '0'
                              : base == 16 && *q >= 'a' && *q <= 'f' ? *q - 'a' + 10
                              : base == 16 && *q >= 'A' && *q <= 'F' ? *q - 'A' + 10 : -1;
                        if (d < 0)
                            break;
                        v = v * base + d;
                    }
                    return digits ? v : -1;
                }
            }
        }
        while (*p && *p != '\n')
            p++;
        if (*p)
            p++;
    }
    return -1;
}

/* True while the DTS-HD route that W was started for is still the current one: enabled, armed,
 * newest reading DTS-HD and no new DTS-HD start since (same seq). Checked right before every
 * command, so a stream change between W's status read and its write sends nothing. */
static int dr_still(u32 seq)
{
    if (LOAD(dr_enabled) && LOAD(dr_armed) == 1 && dr_kind_raw() == K_HD && LOAD(dr_hd_seq) == seq)
        return 1;
    INC(dr_w_aborts);
    if (dr_debug)
        printk(KERN_INFO_ PFX "W: route changed, command not sent\n");
    return 0;
}

/* One round of lg-hdmi-dts's unblock + start_inputctrl for the route `seq`. Returns 1 when both
 * are in the running state (drop flag 1; INCTRL state 2, unmuted, input 0x100), -1 if the route
 * changed under it. */
static int dr_work_round(u32 seq)
{
    int hdmi_ok = 0, inctrl_ok = 0;
    char cmd[32];
    u32 hz = LOAD(dr_hz), i = 0, d = 1000000000U;
    if (dr_read_status(HDMI_STATUS) > 0) {
        long state = dr_field("State"), port = dr_field("Hdmi Port No."), drop = dr_field("Data drop flag");
        if (dr_debug)
            printk(KERN_INFO_ PFX "W: HDMI_IN_0 state %ld port %ld drop %ld\n", state, port, drop);
        if (state == 2 && port == (long)LOAD(dr_port) && drop == 2) {
            if (!dr_still(seq))
                return -1;
            if (!dr_write_cmd(HDMI_CMD, "0x43040008 1 0x100\n"))
                INC(dr_unblocks);
        } else if (state == 2 && port == (long)LOAD(dr_port) && drop == 1) {
            hdmi_ok = 1;
        }
    } else {
        INC(dr_w_errors);
    }
    if (dr_read_status(INCTRL_STATUS) > 0) {
        long state = dr_field("Module State"), type = dr_field("input steam type"), mute = dr_field("Mute");
        if (dr_debug)
            printk(KERN_INFO_ PFX "W: INCTRL_11 state %ld input 0x%lx mute %ld\n", state, type, mute);
        if (type == 0x100 && (state == 1 || state == 3)) {
            const char *pfx = "0x52040004 ";
            while (*pfx)
                cmd[i++] = *pfx++;
            if (!hz || hz > 768000)
                hz = 192000;
            while (d > hz)
                d /= 10;
            for (; d; d /= 10)
                cmd[i++] = (char)('0' + (hz / d) % 10);
            cmd[i++] = '\n';
            cmd[i] = 0;
            if (!dr_still(seq) || dr_write_cmd(INCTRL_CMD, cmd) ||
                !dr_still(seq) || dr_write_cmd(INCTRL_CMD, "0x53030004 0\n") ||
                !dr_still(seq) || dr_write_cmd(INCTRL_CMD, "0x10010000\n"))
                return dr_still(seq) ? 0 : -1;
            INC(dr_starts);
        } else if (type == 0x100 && state == 2 && mute == 1) {
            if (!dr_still(seq))
                return -1;
            if (!dr_write_cmd(INCTRL_CMD, "0x53030004 0\n"))
                INC(dr_starts);
        } else if (type == 0x100 && state == 2 && mute == 0) {
            inctrl_ok = 1;
        }
    } else {
        INC(dr_w_errors);
    }
    INC(dr_w_rounds);
    return hdmi_ok && inctrl_ok;
}

/* Polls the hook state every 50 ms: W starts 150 ms after a DTS-HD start, repeats every 200 ms,
 * stops when running, after 15 rounds (3 s) or when the route ends. Logs the transitions. */
static int dr_thread(void *data)
{
    u32 seen_hd = LOAD(dr_hd_seq), seen_core = LOAD(dr_core_seq), was_hd = 0, was_core = 0, rounds = 0;
    int wait = -1;
    (void)data;
    for (;;) {
        u32 enabled, hd, core;
        msleep_interruptible(50);  /* interruptible: no load-average contribution */
        enabled = LOAD(dr_enabled) && LOAD(dr_armed) == 1;
        if (!enabled && dr_kind_raw() != K_NONE)
            dr_publish(INC(dr_ticket), K_NONE, 1);   /* off: the route ends as if a non-DTS reading came */
        hd = dr_kind_raw() == K_HD;
        core = dr_kind_raw() == K_CORE;
        if (LOAD(dr_hd_seq) != seen_hd) {
            seen_hd = LOAD(dr_hd_seq);
            if (dr_debug)
                printk(KERN_INFO_ PFX "DTS-HD start on port %u (type %u Fs %u reported as 0x3f8)\n",
                       LOAD(dr_port), LOAD(dr_last_type), LOAD(dr_last_fs));
            wait = 3;
            rounds = 0;
        }
        if (LOAD(dr_core_seq) != seen_core) {
            seen_core = LOAD(dr_core_seq);
            if (dr_debug)
                printk(KERN_INFO_ PFX "DTS core start on port %u (type 4 Fs %u reported as PCM, es_label %u)\n",
                       LOAD(dr_port), LOAD(dr_last_fs), LOAD(dr_es_label));
        }
        if (was_hd && !hd) {
            if (dr_debug)
                printk(KERN_INFO_ PFX "DTS-HD route ended (type %u Fs %u, enabled %u)\n", LOAD(dr_last_type),
                       LOAD(dr_last_fs), LOAD(dr_enabled));
            wait = -1;
        }
        if (was_core && !core && dr_debug)
            printk(KERN_INFO_ PFX "DTS core route ended (type %u, enabled %u)\n", LOAD(dr_last_type), LOAD(dr_enabled));
        was_hd = hd;
        was_core = core;
        if (wait > 0)
            wait--;
        if (wait == 0) {
            int done = (!hd || !enabled) ? -1 : dr_work_round(seen_hd);
            if (done < 0) {
                wait = -1;
            } else if (done) {
                if (dr_debug)
                    printk(KERN_INFO_ PFX "W: running after %u round(s) (drop 1, INCTRL started)\n", rounds + 1);
                wait = -1;
            } else if (++rounds >= 15) {
                printk(KERN_WARN_ PFX "W: gave up after %u rounds (3 s)\n", rounds);
                wait = -1;
            } else {
                wait = 4;
            }
        }
    }
    return 0;
}

/* ---- load ---- */
static int dr_patch(void **addresses, u32 *words, int count)
{
    int r;
    get_online_cpus();
    r = ((int (*)(void **, u32 *, int))dr_fns[EF_aarch64_insn_patch_text].address)(addresses, words, count);
    put_online_cpus();
    return r;
}

static int dr_sites_hold(u32 brk)
{
    unsigned int i;
    for (i = 0; i < HOOK_COUNT; i++)
        if (*(volatile u32 *)dr_sites[i] != (brk ? DR_BRK_INSN : dr_hooks[i].word))
            return 0;
    return 1;
}

/* Every function by name, sized up to the next symbol, of the analysed shape; every hook at its
 * pinned address with the stock word and within branch range of its slot. NULL or the reason. */
static const char *dr_verify(char *why_word, u32 *bad_word)
{
    unsigned int i;
    int (*size_offset)(u64, unsigned long *, unsigned long *) =
        (int (*)(u64, unsigned long *, unsigned long *))kallsyms_lookup_name("kallsyms_lookup_size_offset");
    if (!size_offset)
        return "kallsyms_lookup_size_offset";
    for (i = 0; i < EF_COUNT; i++) {
        unsigned long size = 0, offset = 1;
        dr_fns[i].address = kallsyms_lookup_name(dr_functions[i].name);
        if (dr_fns[i].address)
            size_offset(dr_fns[i].address, &size, &offset);
        if (!dr_fns[i].address || offset || size != 4UL * dr_functions[i].count)
            return dr_functions[i].name;
        dr_fns[i].words = (const u32 *)dr_fns[i].address;
        dr_fns[i].count = dr_functions[i].count;
    }
    /* hooked words first, so a patched site is reported as such rather than as a shape change */
    for (i = 0; i < HOOK_COUNT; i++) {
        const struct dr_hook *h = &dr_hooks[i];
        u64 site = dr_fns[h->function].address + h->offset, slot = (u64)&dr_slots[i][1];
        s64 back = (s64)(site + 4 - slot);
        u32 w;
        if (site != h->va || !RELOCATABLE(h->word) || back >= (1L << 27) || back < -(1L << 27))
            return h->tag;
        w = *(volatile u32 *)site;
        if (w != h->word) {
            *why_word = 1;
            *bad_word = w;
            return h->tag;
        }
        dr_sites[i] = site;
    }
    for (i = 0; i < EF_COUNT; i++) {
        struct earc_scan scan;
        earc_scan(&dr_fns[i], 0, 0, &scan);
        if (scan.shape != dr_functions[i].shape)
            return dr_functions[i].name;
    }
    return 0;
}

static int dr_fill_slots(void)
{
    void *addresses[2 * HOOK_COUNT];
    u32 words[2 * HOOK_COUNT];
    unsigned int i;
    for (i = 0; i < HOOK_COUNT; i++) {
        u64 slot = (u64)dr_slots[i];
        addresses[2 * i] = (void *)slot;
        words[2 * i] = dr_hooks[i].word;
        addresses[2 * i + 1] = (void *)(slot + 4);
        words[2 * i + 1] = 0x14000000U | (u32)(((dr_sites[i] + 4 - (slot + 4)) >> 2) & 0x3ffffffU);
    }
    if (dr_patch(addresses, words, 2 * HOOK_COUNT))
        return -1;
    for (i = 0; i < 2 * HOOK_COUNT; i++)
        if (*(volatile u32 *)addresses[i] != words[i])
            return -1;
    return 0;
}

static int dr_patch_sites(int brk)
{
    void *addresses[HOOK_COUNT];
    u32 words[HOOK_COUNT];
    unsigned int i;
    for (i = 0; i < HOOK_COUNT; i++) {
        addresses[i] = (void *)dr_sites[i];
        words[i] = brk ? DR_BRK_INSN : dr_hooks[i].word;
    }
    return dr_patch(addresses, words, HOOK_COUNT);
}

static int dr_init(void)
{
    char why_word = 0;
    u32 bad_word = 0;
    const char *mismatch;
    void *task;
    int r;

    printk(KERN_INFO_ PFX "load: enabled=%u port=%u hra=%u core=%u es_label=%u e1_type=%u b1_hd_ct=%u b1_mo0=%u "
           "hd_lead_ms=%u hz=%u debug=%u dry=%u\n", dr_enabled, dr_port, dr_hra, dr_core, dr_es_label, dr_e1_type,
           dr_b1_hd_ct, dr_b1_mo0, dr_hd_lead_ms, dr_hz, dr_debug, dr_dry);
    if (kallsyms_lookup_name("earc_hold_state")) {
        printk(KERN_ERR_ PFX "REFUSED: earc_hold is loaded (same site as B1); reboot without it\n");
        return -16;
    }
    mismatch = dr_verify(&why_word, &bad_word);
    if (mismatch && why_word) {
        printk(KERN_ERR_ PFX "REFUSED: site %s word %08x is not the stock word%s\n", mismatch, bad_word,
               bad_word == DR_BRK_INSN ? " (dts_route already armed)"
               : bad_word == EARC_ROUTE_BRK_INSN ? " (earc_route)"
               : (bad_word & 0xfc000000U) == 0x14000000U ? " (a branch: earc_hold or another patch)" : "");
        return -16;
    }
    if (mismatch) {
        printk(KERN_ERR_ PFX "REFUSED: not the analysed code (%s); not C1 03.53.45, or earc_route/earc_hold present\n",
               mismatch);
        return -19;
    }
    printk(KERN_INFO_ PFX "checks OK: %u functions by shape; A1 %lx A2 %lx B1 %lx C1 %lx E1 %lx stock; slots %lx\n",
           (unsigned int)EF_COUNT, dr_sites[HOOK_A1], dr_sites[HOOK_A2], dr_sites[HOOK_B1], dr_sites[HOOK_C1],
           dr_sites[HOOK_E1], (u64)dr_slots);
    if (dr_dry) {
        printk(KERN_INFO_ PFX "dry run: nothing written; the load fails on purpose (-EAGAIN)\n");
        return -11;
    }
    if (dr_fill_slots()) {
        printk(KERN_ERR_ PFX "REFUSED: resume slots not written\n");
        return -5;
    }
    ((void (*)(void *))dr_fns[EF_register_break_hook].address)(&dr_hook);
    r = dr_patch_sites(1);
    if (dr_sites_hold(1)) {
        STORE(dr_armed, 1);
    } else if (dr_sites_hold(0)) {
        ((void (*)(void *))dr_fns[EF_unregister_break_hook].address)(&dr_hook);
        printk(KERN_ERR_ PFX "REFUSED: text patch failed (%d), nothing changed\n", r);
        return r ? r : -5;
    } else {
        /* partly patched: the BRK handler must stay; every hook passes through for good */
        STORE(dr_armed, 2);
        STORE(dr_enabled, 0);
        printk(KERN_ERR_ PFX "partial patch (%d): staying loaded, inert; reboot to clear\n", r);
        return 0;
    }
    task = kthread_create_on_node(dr_thread, 0, -1, "dts_route");
    if (!task || IS_ERR_(task)) {
        printk(KERN_WARN_ PFX "armed but no worker thread (%ld): translation only, no unblock/INCTRL start\n",
               (long)task);
    } else {
        wake_up_process(task);
        STORE(dr_worker, 1);
    }
    printk(KERN_INFO_ PFX "armed: %u hooks (BRK #0x%x), enabled=%u; off: echo 0 > /sys/module/dts_route/parameters/enabled\n",
           (unsigned int)HOOK_COUNT, DR_BRK_IMM, dr_enabled);
    return 0;
}
