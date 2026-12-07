"""dts_route.ko (kmod/): the route-state logic on the host.

The module's own functions (dr_is_hd, dr_publish, dr_kind_raw, dr_kind_fresh, dr_translate, dr_apply) are cut out of
kmod/dts_route.c unchanged and compiled with host stubs (fake clock, printk off), then driven through the orderings that
matter on the TV:
- two readers racing around a format change: an older reading's verdict must never overwrite a newer one;
- DTS-HD -> PCM: decoder_config (A2) of the PCM decoder ends the route before the output connect (B1), so B1 leaves
  the PCM output type alone;
- a decoder for another HDMI port ends the route; an A1 poll of another port does not;
- HDMI -> TV app (no reading at all): B1 stops rewriting once the newest DTS reading is older than fresh_ms;
- Dolby / PCM never translated; core only with core=1;
- the 2026-12-05 TV failures, replayed: libumi's st 2 ct 1 mo 1 write 1.5 s into a DTS-HD start must reach the handler
  as ct 6 mo 0 (TrueHD's values, so the BYPASS output stays); a DTS-HD reading 200-250 ms after PCM -> NO_AUDIO is
  held as NO_AUDIO for hd_lead_ms (lg-hdmi-dts's ahdmi deferral would hide the NO_AUDIO and no decoder would open);
- the one always-on mode (DESIGN.md 6, core=1 es_label=1 by default since 2026-12-07): title sequences as Kodi plays
  them (menu PCM -> MA -> core -> DTS:X -> TrueHD -> core ...), with the HAL readings seen on the TV (DTS core starts
  with a transient AC-3 reading, DTS-HD with a transient PCM at 192 kHz, link resets as NO_AUDIO), pause / seek, and
  the route / start counters the runbook reads;
- a pthread stress run of dr_publish on several cores: the final state is the newest ticket's verdict.
Needs a C compiler (cc). Nothing here touches the TV."""
import os, re, shutil, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'kmod', 'dts_route.c')
FUNCS = ('dr_is_hd', 'dr_publish', 'dr_kind_raw', 'dr_kind_fresh', 'dr_translate', 'dr_apply', 'dr_break')

STUBS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long u64; typedef long s64; typedef int s32;
#define LOAD(v) __atomic_load_n(&(v), __ATOMIC_RELAXED)
#define STORE(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELAXED)
#define INC(v) __atomic_add_fetch(&(v), 1, __ATOMIC_RELAXED)
#define PFX "dts_route: "
#define KERN_INFO_ ""
static int printk(const char *f, ...) { (void)f; return 0; }
static u64 fake_ns = 1000000000UL;
static u64 ktime_get_mono_fast_ns(void) { return fake_ns; }
#define T_NO_AUDIO 1
#define T_PCM 2
#define T_DTS 4
#define T_DTS_HD 202
#define T_DTS_HRA 203
#define T_UNKNOWN_MAT 0x3f8
enum { HOOK_A1, HOOK_A2, HOOK_B1, HOOK_C1, HOOK_E1, HOOK_COUNT };
#define DR_BRK_ESR (0xf2000000U | 0xd75U)
static u64 dr_sites[HOOK_COUNT] = {0x1000, 0x2000, 0x3000, 0x4000};
static u32 dr_slots[HOOK_COUNT][2];
static u32 dr_armed = 1;
struct target_pt_regs { u64 regs[31]; u64 sp; u64 pc; u64 pstate; };
static u32 dr_enabled = 1, dr_port = 3, dr_hra, dr_core, dr_es_label, dr_debug, dr_fresh_ms = 2000;
static u32 dr_hd_hold_ms, dr_hold, dr_e1_type, dr_b1_hd_ct = 6, dr_b1_mo0 = 1, dr_hd_lead_ms = 450;
static u32 dr_hd_active, dr_core_active, dr_route;
static u32 dr_hits, dr_a1_hits, dr_a2_hits, dr_translations, dr_b1_rewrites, dr_c1_rewrites, dr_e1_rewrites;
static u32 dr_stale_drops, dr_b1_stale, dr_w_aborts, dr_holdovers, dr_ignored, dr_leads;
enum { K_NONE, K_HD, K_CORE };
static u32 dr_ticket;
static u64 dr_state;
static u64 dr_dts_ns;
static u32 dr_hd_seq, dr_core_seq, dr_last_type, dr_last_fs;
static u64 dr_run_ns;
static u32 dr_prev_rep;
'''

DRIVER = r'''
/* A1: x22 = port, [sp+0x9c] type, [sp+0xa0] Fs.  A2: x28 port, [sp+0x12c] type, +0x130 Fs ([sp+0x128] is GetAudioInfo's own field, not the port).
 * B1: x1 -> request, +0x48 st, +0x50 ct, +0x68 mo.  Returns the type the hooked code goes on with. */
static u8 frame[0x200] __attribute__((aligned(16)));
static u32 a1(u32 port, u32 type, u32 fs)
{
    struct target_pt_regs r = {0};
    r.regs[22] = port; r.sp = (u64)frame;
    *(u32 *)(frame + 0x9c) = type; *(u32 *)(frame + 0xa0) = fs;
    dr_apply(HOOK_A1, &r);
    return *(u32 *)(frame + 0x9c);
}
static u32 a2(u32 port, u32 type, u32 fs)
{
    struct target_pt_regs r = {0};
    r.regs[28] = port; r.sp = (u64)frame;
    /* GetAudioInfo's own field at +0x128: never the port (the TV run of 2026-12-05 had a non-port value there) */
    *(u32 *)(frame + 0x128) = 0xdead0000u ^ port; *(u32 *)(frame + 0x12c) = type; *(u32 *)(frame + 0x130) = fs;
    dr_apply(HOOK_A2, &r);
    return *(u32 *)(frame + 0x12c);
}
static int b1_returned;   /* 1 if the last B1 call made the handler return 0 at once (hold) */
static u64 b1_mo;         /* mo (mixing) as the handler will read it after the last B1 call */
static u64 b1m(u64 st, u64 ct, u64 mo)
{
    u64 req[16] = {0};
    struct target_pt_regs r = {0};
    req[0x48 / 8] = st; req[0x50 / 8] = ct; req[0x68 / 8] = mo; r.regs[1] = (u64)req;
    b1_returned = dr_apply(HOOK_B1, &r);
    b1_mo = req[0x68 / 8];
    return req[0x50 / 8];
}
static u64 b1(u64 st, u64 ct) { return b1m(st, ct, 0); }
static u32 c1(u32 w0)
{
    struct target_pt_regs r = {0};
    r.regs[0] = w0;
    dr_apply(HOOK_C1, &r);
    return (u32)r.regs[0];
}
static u32 e1(u32 output, u32 type)
{
    struct target_pt_regs r = {0};
    r.regs[0] = output; r.regs[1] = type;
    dr_apply(HOOK_E1, &r);
    return (u32)r.regs[1];
}
static void reset(void)
{
    dr_state = 0; dr_ticket = 0; dr_dts_ns = 0; dr_hd_seq = dr_core_seq = 0; dr_stale_drops = dr_b1_stale = 0;
    dr_core = 0; dr_es_label = 0; dr_fresh_ms = 2000; dr_enabled = 1; fake_ns = 1000000000UL;
    dr_hd_hold_ms = 0; dr_hold = 0; dr_holdovers = dr_ignored = 0; dr_e1_type = 0; dr_b1_hd_ct = 6; dr_e1_rewrites = 0;
    dr_b1_mo0 = 1; dr_hd_lead_ms = 450; dr_leads = 0; dr_run_ns = 0; dr_prev_rep = 0; dr_last_type = 0; dr_b1_rewrites = 0;
    dr_route = 0; dr_c1_rewrites = 0; dr_translations = 0;
}
/* the module's defaults since DESIGN.md 6: one mode, core and es_label on */
static void reset_auto(void) { reset(); dr_core = 1; dr_es_label = 1; }
/* n A1 polls 50 ms apart (the TV polls ~13-20 / s during playback) */
static u32 poll(int n, u32 type, u32 fs) { u32 r = 0; while (n-- > 0) { fake_ns += 50000000UL; r = a1(3, type, fs); } return r; }
#define MS(x) (fake_ns += (u64)(x) * 1000000UL)
static int fails;
#define CHECK(name, cond) do { if (cond) printf("ok   %s\n", name); else { printf("FAIL %s\n", name); fails++; } } while (0)

/* stress: threads publish random verdicts; log[ticket] = kind; the final state must be the newest ticket's */
#define NT 8
#define PER 200000
static u8 *log_kind;
static volatile int go;
static void *worker(void *arg)
{
    unsigned s = (unsigned)(unsigned long)arg * 2654435761u + 1;
    while (!go) ;
    for (int i = 0; i < PER; i++) {
        u32 t = INC(dr_ticket), k;
        s = s * 1103515245u + 12345u; k = (s >> 16) % 3;
        log_kind[t] = (u8)k;
        dr_publish(t, k, 1);
    }
    return 0;
}
static volatile int stop_mon; static int mon_backwards;
static void *monitor(void *arg)
{
    u32 last = 0; (void)arg;
    while (!stop_mon) {
        u32 t = (u32)(__atomic_load_n(&dr_state, __ATOMIC_ACQUIRE) >> 32);
        if ((s32)(t - last) < 0) mon_backwards++;
        last = t;
    }
    return 0;
}

int main(void)
{
    /* 1. DTS-HD start: translated, route HD, B1 ct 1/2 -> 6 */
    reset();
    CHECK("A1 202@192k -> 0x3f8", a1(3, 202, 192000) == 0x3f8);
    CHECK("A2 202@192k -> 0x3f8", a2(3, 202, 192000) == 0x3f8);
    CHECK("route HD, one start", dr_kind_raw() == K_HD && dr_hd_seq == 1);
    CHECK("B1 st 2 ct 1 -> 6", b1(2, 1) == 6);
    CHECK("B1 st 2 ct 2 -> 6", b1(2, 2) == 6);
    CHECK("B1 st 1 untouched", b1(1, 1) == 1);

    /* 2. DTS-HD -> PCM: the PCM decoder's decoder_config ends the route before B1 */
    a2(3, 2, 48000);
    CHECK("A2 PCM on port ends the route", dr_kind_raw() == K_NONE);
    CHECK("B1 for the PCM output untouched", b1(2, 1) == 1 && b1(2, 2) == 2);

    /* 3. TrueHD after DTS-HD: A1 16 ends it, B1 leaves TrueHD's own ct alone */
    reset(); a1(3, 202, 192000);
    CHECK("A1 TrueHD not translated", a1(3, 16, 192000) == 16);
    CHECK("TrueHD ends the route", dr_kind_raw() == K_NONE && b1(2, 1) == 1);
    CHECK("Dolby / MAT / PCM never translated",
          a1(3, 3, 48000) == 3 && a1(3, 14, 192000) == 14 && a1(3, 17, 192000) == 17 && a2(3, 2, 48000) == 2);

    /* 4. ports: A2 for another port ends the route, an A1 poll of another port does not */
    reset(); a1(3, 202, 192000);
    a1(1, 2, 48000);
    CHECK("A1 on another port keeps the route", dr_kind_raw() == K_HD);
    CHECK("A1 on another port is not translated", a1(1, 202, 192000) == 202);
    a2(1, 2, 48000);
    CHECK("A2 for another port ends the route", dr_kind_raw() == K_NONE);

    /* 5. stale verdict: reader X takes its ticket before Y but publishes after */
    reset();
    { u32 tx = INC(dr_ticket), ty = INC(dr_ticket);
      dr_publish(ty, K_NONE, 1);
      CHECK("older reading's verdict dropped", dr_publish(tx, K_HD, 1) == -1 && dr_kind_raw() == K_NONE);
      CHECK("stale drop counted", dr_stale_drops == 1);
      tx = INC(dr_ticket); ty = INC(dr_ticket);
      dr_publish(ty, K_HD, 1);
      CHECK("older NONE cannot end a newer DTS-HD", dr_publish(tx, K_NONE, 1) == -1 && dr_kind_raw() == K_HD); }

    /* 6. ticket wrap */
    reset(); dr_ticket = 0xfffffffeu;
    { u32 t1 = INC(dr_ticket), t2 = INC(dr_ticket), t3 = INC(dr_ticket);  /* ffffffff, 0, 1 */
      dr_state = ((u64)0xfffffff0u << 32);
      CHECK("publish across wrap (ffffffff)", dr_publish(t1, K_HD, 1) == K_NONE);
      CHECK("publish across wrap (0)", dr_publish(t2, K_NONE, 1) == K_HD);
      CHECK("publish across wrap (1)", dr_publish(t3, K_HD, 1) == K_NONE && dr_kind_raw() == K_HD); }

    /* 7. freshness: HDMI -> TV app gives no reading; B1 stops after fresh_ms */
    reset(); a1(3, 202, 192000);
    fake_ns += 1900000000UL;
    CHECK("B1 at 1.9 s rewrites", b1(2, 1) == 6);
    fake_ns += 200000000UL;
    CHECK("B1 at 2.1 s leaves it", b1(2, 1) == 1 && dr_b1_stale == 1);
    a1(3, 202, 192000);
    CHECK("a new DTS-HD reading refreshes", b1(2, 1) == 6 && dr_hd_seq == 1);
    dr_fresh_ms = 0; fake_ns += 60000000000UL;
    CHECK("fresh_ms 0 = no limit", b1(2, 1) == 6);

    /* 8. core: off by default; on: 4@48k -> 2, B1 ct 1 -> 2 only, C1 only with es_label */
    reset();
    CHECK("core off: DTS not translated", a1(3, 4, 48000) == 4 && dr_kind_raw() == K_NONE);
    dr_core = 1;
    CHECK("core on: 4@48k -> 2", a1(3, 4, 48000) == 2 && dr_kind_raw() == K_CORE && dr_core_seq == 1);
    CHECK("core: B1 ct 1 -> 2, ct 2 kept", b1(2, 1) == 2 && b1(2, 2) == 2);
    CHECK("core: C1 off without es_label", c1(0) == 0);
    dr_es_label = 1;
    CHECK("core: C1 0 -> 1 with es_label", c1(0) == 1);
    CHECK("core at 44.1k not translated", a1(3, 4, 44100) == 4 && dr_kind_raw() == K_NONE);
    CHECK("C1 off once core ended", c1(0) == 0);

    /* 8b. E1 (TV 2026-12-05): while DTS-HD is fresh, IEC output 3's encoded type is forced to e1_type (5, TrueHD's);
     * B1's ct for DTS-HD is b1_hd_ct (0 = leave) */
    reset();
    CHECK("E1 off by default", a1(3, 202, 192000) == 0x3f8 && e1(3, 6) == 6 && e1(3, 0) == 0 && dr_e1_rewrites == 0);
    reset(); dr_e1_type = 5;
    CHECK("E1 idle: type 6 untouched", e1(3, 6) == 6 && e1(3, 0) == 0 && dr_e1_rewrites == 0);
    a1(3, 202, 192000);
    CHECK("E1 DTS-HD: 6 -> 5, 0 -> 5, 5 kept", e1(3, 6) == 5 && e1(3, 0) == 5 && e1(3, 5) == 5 && dr_e1_rewrites == 2);
    CHECK("E1 DTS-HD: other outputs untouched", e1(2, 6) == 6 && e1(1, 0) == 0);
    dr_e1_type = 0;
    CHECK("E1 off (e1_type 0)", e1(3, 6) == 6);
    dr_e1_type = 9;
    CHECK("E1 invalid e1_type ignored", e1(3, 6) == 6);
    dr_e1_type = 5; dr_enabled = 0;
    CHECK("E1 disabled module untouched", e1(3, 6) == 6);
    dr_enabled = 1; fake_ns += 2100000000UL;
    CHECK("E1 stale route (2.1 s) untouched", e1(3, 6) == 6);
    a1(3, 202, 192000);
    dr_b1_hd_ct = 0;
    CHECK("b1_hd_ct 0: B1 leaves ct 1", b1(2, 1) == 1);
    dr_b1_hd_ct = 5;
    CHECK("b1_hd_ct 5: B1 ct 1 -> 5", b1(2, 1) == 5);
    a1(3, 4, 48000);
    CHECK("E1 core route untouched", e1(3, 6) == 6);
    reset(); dr_e1_type = 5;
    a1(3, 16, 192000);
    CHECK("E1 TrueHD untouched", e1(3, 6) == 6 && e1(3, 0) == 0);

    /* 8c. B1 mo (TV 2026-12-05 5b / 5c): 1.5 s after decoder_start libumi writes st 2 ct 1 cn 0 sr 0 mo 1 for the
     * DTS-HD stream; mo 1 makes the selector MAT-encode the mixer (0x216) instead of BYPASS. B1 must hand the
     * handler TrueHD's st 2 ct 6 mo 0 */
    reset(); a1(3, 202, 192000);
    CHECK("B1 libumi 2,1 mo 1 -> ct 6 mo 0", b1m(2, 1, 1) == 6 && b1_mo == 0 && dr_b1_rewrites == 1);
    CHECK("B1 2,6 mo 1 -> mo 0", b1m(2, 6, 1) == 6 && b1_mo == 0 && dr_b1_rewrites == 2);
    CHECK("B1 2,6 mo 0 (earc_early / TrueHD values) untouched", b1m(2, 6, 0) == 6 && b1_mo == 0 && dr_b1_rewrites == 2);
    CHECK("B1 st 1 mo 1 untouched", b1m(1, 1, 1) == 1 && b1_mo == 1);
    dr_b1_mo0 = 0;
    CHECK("b1_mo0 0: ct 6, mo left at 1 (the 5b behaviour)", b1m(2, 1, 1) == 6 && b1_mo == 1);
    CHECK("b1_mo0 0: 2,6 mo 1 left alone", b1m(2, 6, 1) == 6 && b1_mo == 1);
    dr_b1_mo0 = 1;
    reset(); a1(3, 16, 192000);
    CHECK("B1 TrueHD route: mo never touched", b1m(2, 1, 1) == 1 && b1_mo == 1 && b1m(2, 6, 1) == 6 && b1_mo == 1);
    reset(); dr_core = 1; a1(3, 4, 48000);
    CHECK("B1 core route: mo never touched", b1m(2, 1, 1) == 2 && b1_mo == 1);
    reset(); a1(3, 202, 192000); MS(2100);
    CHECK("B1 stale DTS-HD route: mo untouched", b1m(2, 1, 1) == 1 && b1_mo == 1);

    /* 8d. A1 lead (TV 2026-12-05 5b phase 1 / 5d): PCM -> NO_AUDIO -> 202 after 200-250 ms; lg-hdmi-dts's ahdmi
     * deferral hides the NO_AUDIO for ~6 polls, so 0x15 must not be reported before hd_lead_ms */
    reset();
    a1(3, 2, 48000); MS(50);
    a1(3, 1, 0); MS(200);
    CHECK("lead: 202 at +200 ms after PCM -> NO_AUDIO reported as NO_AUDIO", a1(3, 202, 192000) == 1 && dr_leads == 1);
    CHECK("lead: no route, no start yet", dr_kind_raw() == K_NONE && dr_hd_seq == 0);
    CHECK("lead: B1 leaves libumi's PCM write alone", b1m(2, 1, 0) == 1);
    MS(200);
    CHECK("lead: still NO_AUDIO at +400 ms", a1(3, 202, 192000) == 1 && dr_leads == 2);
    MS(60);
    CHECK("lead over at +460 ms: 0x3f8, route starts", a1(3, 202, 192000) == 0x3f8 && dr_kind_raw() == K_HD && dr_hd_seq == 1);
    MS(50);
    CHECK("lead: once the route runs, no more lead", a1(3, 202, 192000) == 0x3f8 && dr_leads == 2);
    CHECK("lead: A2 of the MAT decoder translated", a2(3, 202, 192000) == 0x3f8);
    /* PCM -> 202 with no NO_AUDIO reading: the run starts at the first 202 */
    reset();
    a1(3, 2, 48000); MS(50);
    CHECK("lead: PCM -> 202 directly held", a1(3, 202, 192000) == 1);
    MS(440);
    CHECK("lead: still held at +440 ms", a1(3, 202, 192000) == 1);
    MS(20);
    CHECK("lead: released at +460 ms", a1(3, 202, 192000) == 0x3f8);
    /* NO_AUDIO already long (idle, or 5c start 1: 455 ms): no hold */
    reset();
    a1(3, 2, 48000); MS(50); a1(3, 1, 0); MS(455);
    CHECK("lead: 202 at +455 ms passes at once", a1(3, 202, 192000) == 0x3f8 && dr_leads == 0);
    /* after the HDMI link reset the last report was 0x3f8, not PCM: no deferral, no lead */
    reset();
    a1(3, 202, 192000); MS(700); a1(3, 1, 0); MS(100);
    CHECK("lead: after 0x3f8 -> NO_AUDIO (link reset) none", a1(3, 202, 192000) == 0x3f8 && dr_leads == 0);
    /* TrueHD / Dolby / A2 never held; hd_lead_ms 0 = off */
    reset(); a1(3, 2, 48000); MS(50); a1(3, 1, 0); MS(100);
    CHECK("lead: TrueHD never held", a1(3, 16, 192000) == 16 && dr_leads == 0);
    reset(); a1(3, 2, 48000); MS(50); a1(3, 1, 0); MS(100);
    CHECK("lead: A2 never held", a2(3, 202, 192000) == 0x3f8 && dr_leads == 0);
    reset(); dr_hd_lead_ms = 0; a1(3, 2, 48000); MS(50); a1(3, 1, 0); MS(100);
    CHECK("lead off (hd_lead_ms 0)", a1(3, 202, 192000) == 0x3f8 && dr_leads == 0);
    /* core reports PCM: a DTS-HD start after core is held too (userspace last saw PCM) */
    reset(); dr_core = 1; a1(3, 4, 48000); MS(50); a1(3, 1, 0); MS(100);
    CHECK("lead: after core (reported PCM) held", a1(3, 202, 192000) == 1);
    /* another port's PCM poll does not arm the lead for ours */
    reset(); a1(3, 1, 0); a1(1, 2, 48000); MS(100);
    CHECK("lead: other port's PCM ignored", a1(3, 202, 192000) == 0x3f8);
    /* 5b / 5c end to end: lead, start, earc_early ct 6, libumi ct 1 mo 1 at +1.5 s -> TrueHD values */
    reset();
    a1(3, 2, 48000); MS(40); a1(3, 1, 0); MS(200); a1(3, 202, 192000); MS(260);
    CHECK("5b replay: start after the lead", a1(3, 202, 192000) == 0x3f8 && a2(3, 202, 192000) == 0x3f8);
    CHECK("5b replay: earc_early 2,6 mo 0 passes", b1m(2, 6, 0) == 6 && b1_mo == 0);
    { int i; for (i = 0; i < 30; i++) { MS(50); a1(3, 202, 192000); } }
    CHECK("5b replay: libumi 2,1 mo 1 at +1.5 s -> 2,6 mo 0", b1m(2, 1, 1) == 6 && b1_mo == 0);
    MS(50);
    CHECK("5b replay: stop ends the route, libumi's PCM write passes", a1(3, 1, 0) == 1 && b1m(2, 1, 0) == 1);

    /* 8e. one always-on mode (DESIGN.md 6). Readings as the TV showed them: DTS-HD MA / DTS:X start with HAL 2 @ 192k
     * then 202 @ 192k (5c, evening 3); plain DTS core with HAL 3 (AC-3) @ 48k for ~1.3 s, then 4 @ 48k after the link
     * resets (s4); every stop / link reset is NO_AUDIO. Each title must end on its own route with no parameter write. */
    reset_auto();
    /* menu (PCM) -> Anatomy of a Fall (MA) */
    poll(5, 2, 48000); a1(3, 1, 0); MS(30); a1(3, 2, 192000);
    CHECK("P6 MA: transient PCM @ 192k not a route", dr_route == K_NONE);
    MS(20);
    CHECK("P6 MA: 202 after PCM held by the lead", a1(3, 202, 192000) == 1 && dr_route == K_NONE);
    CHECK("P6 MA: released after hd_lead_ms", poll(10, 202, 192000) == 0x3f8 && dr_route == K_HD && dr_hd_seq == 1 && dr_core_seq == 0);
    CHECK("P6 MA: A2 of the MAT decoder", a2(3, 202, 192000) == 0x3f8);
    CHECK("P6 MA: libumi 2,1 mo 1 -> 2,6 mo 0", b1m(2, 1, 1) == 6 && b1_mo == 0);
    CHECK("P6 MA: no ES label on DTS-HD", c1(0) == 0 && dr_c1_rewrites == 0);
    /* seek / pause: Kodi keeps HBR bursts flowing (silence bank), or the HDMI link resets (NO_AUDIO, then 202 again) */
    poll(40, 202, 192000);
    CHECK("P6 MA pause (bursts keep flowing): same route, no new start", dr_route == K_HD && dr_hd_seq == 1);
    a1(3, 1, 0);
    CHECK("P6 MA link reset: route ends at NO_AUDIO", dr_route == K_NONE);
    MS(900);
    CHECK("P6 MA after the reset: 0x3f8 at once (no lead after 0x3f8)", a1(3, 202, 192000) == 0x3f8 && dr_route == K_HD && dr_hd_seq == 2);
    { u32 leads = dr_leads;
    /* MA -> stop -> American Hustle (plain DTS core): HAL 3 @ 48k first, then 4 @ 48k */
    a1(3, 1, 0); MS(400);
    CHECK("P6 core: transient AC-3 reading passes as AC-3", poll(26, 3, 48000) == 3 && dr_route == K_NONE);
    CHECK("P6 core: B1 leaves the AC-3 output (earc_early's 2,2)", b1(2, 2) == 2);
    a1(3, 1, 0); MS(800);
    CHECK("P6 core: 4 @ 48k -> PCM, core route", a1(3, 4, 48000) == 2 && dr_route == K_CORE && dr_core_seq == 1);
    CHECK("P6 core: A2 of the PCM decoder", a2(3, 4, 48000) == 2 && dr_route == K_CORE);
    CHECK("P6 core: B1 ct 1 -> 2", b1(2, 1) == 2);
    CHECK("P6 core: C1 ES label", c1(0) == 1);
    CHECK("P6 core: no lead on core", dr_leads == leads);
    /* core pause / seek: the bank's core silence keeps type 4; or NO_AUDIO and 4 again */
    CHECK("P6 core pause: route kept", poll(100, 4, 48000) == 2 && dr_route == K_CORE && dr_core_seq == 1 && c1(0) == 1);
    a1(3, 1, 0); MS(300);
    CHECK("P6 core seek: back on the core route", a1(3, 4, 48000) == 2 && dr_route == K_CORE && dr_core_seq == 2); }
    /* core -> next title Mamma Mia! (DTS:X, 202): userspace last saw PCM (core is reported as PCM), so the lead holds */
    a1(3, 1, 0); MS(100);
    CHECK("P6 core -> DTS:X: held as NO_AUDIO first", a1(3, 202, 192000) == 1 && dr_route == K_NONE);
    CHECK("P6 core -> DTS:X: ES label off once core ended", c1(0) == 0);
    CHECK("P6 core -> DTS:X: route DTS-HD after the lead", poll(10, 202, 192000) == 0x3f8 && dr_route == K_HD && dr_hd_seq == 3);
    CHECK("P6 DTS:X: B1 DTS-HD rewrite, C1 untouched", b1m(2, 1, 1) == 6 && b1_mo == 0 && c1(0) == 0);
    /* DTS:X -> TrueHD (Star Wars): Dolby never translated, nothing rewritten */
    a1(3, 1, 0); MS(500);
    CHECK("P6 -> TrueHD: untouched", poll(20, 16, 192000) == 16 && dr_route == K_NONE && b1m(2, 1, 1) == 1 && b1_mo == 1 && c1(0) == 0);
    /* TrueHD -> core directly (the MS12 PCM renderer question of DESIGN.md 5.6 is TV-only; here: the route) */
    a1(3, 1, 0); MS(300); poll(20, 3, 48000); a1(3, 1, 0); MS(800);
    CHECK("P6 TrueHD -> core: core route", poll(5, 4, 48000) == 2 && dr_route == K_CORE && dr_core_seq == 3 && c1(0) == 1);
    /* core -> DD+ (No Hard Feelings): route ends, DD+ untouched */
    a1(3, 1, 0); MS(300);
    CHECK("P6 core -> DD+: untouched", poll(10, 14, 192000) == 14 && dr_route == K_NONE && b1(2, 5) == 5 && c1(0) == 0);
    /* DD+ -> MA: DD+ was reported as itself, not PCM: no lead (no deferral after DD+) */
    a1(3, 1, 0); MS(100);
    CHECK("P6 DD+ -> MA: no lead", a1(3, 202, 192000) == 0x3f8 && dr_route == K_HD && dr_hd_seq == 4);
    /* readings that must never pick a route */
    reset_auto();
    CHECK("P6 never: DTS @ 44.1k / 96k / 192k", a1(3, 4, 44100) == 4 && a1(3, 4, 96000) == 4 && a1(3, 4, 192000) == 4 && dr_route == K_NONE);
    CHECK("P6 never: DTS-HD @ 48k / Fs 0 (link reset)", a1(3, 202, 48000) == 202 && a1(3, 202, 0) == 202 && dr_route == K_NONE);
    CHECK("P6 never: HRA (203) without hra=1", a1(3, 203, 192000) == 203 && dr_route == K_NONE);
    CHECK("P6 never: other port's DTS", a1(1, 4, 48000) == 4 && a1(1, 202, 192000) == 202 && dr_route == K_NONE);
    CHECK("P6 never: counters untouched", dr_hd_seq == 0 && dr_core_seq == 0 && dr_translations == 0);
    /* rollback setting (`on hd`: core=0 es_label=0) = the 2026-12-07 behaviour: plain DTS stays type 4, no route */
    reset();
    CHECK("P6 on hd: plain DTS untranslated (12-07 American Hustle)", a1(3, 4, 48000) == 4 && dr_route == K_NONE && c1(0) == 0);
    CHECK("P6 on hd: DTS-HD still routed", poll(3, 202, 192000) == 0x3f8 && dr_route == K_HD);
    /* route mirrors the published kind, also for a stale-dropped reading */
    reset_auto(); a1(3, 4, 48000);
    { u32 t = INC(dr_ticket) - 2;   /* an older ticket than the one just published */
      dr_publish(t, K_HD, 1);
      CHECK("P6 route kept on a stale verdict", dr_route == K_CORE && dr_stale_drops == 1); }

    /* 9. enabled=0: nothing translated, nothing published */
    reset(); dr_enabled = 0;
    CHECK("disabled: 202 passes", a1(3, 202, 192000) == 202 && dr_kind_raw() == K_NONE);
    dr_enabled = 1;

    /* 10. hold (earc_hold merged): Dolby start, libumi writes 2,1 -> ignored; works with enabled=0 */
    reset(); dr_hold = 1;
    CHECK("hold: st 2 ct 1 ignored (handler returns 0)", b1(2, 1) == 1 && b1_returned == 1 && dr_ignored == 1);
    CHECK("hold: ct 5 / ct 6 pass", b1(2, 5) == 5 && !b1_returned && b1(2, 6) == 6 && !b1_returned);
    CHECK("hold: st 1 passes", b1(1, 1) == 1 && !b1_returned);
    dr_enabled = 0;
    CHECK("hold works with enabled=0", b1(2, 1) == 1 && b1_returned == 1);
    dr_enabled = 1; dr_hold = 0;
    CHECK("hold off: passes", b1(2, 1) == 1 && !b1_returned);
    reset(); dr_hold = 1; a1(3, 202, 192000);
    CHECK("DTS-HD rewrite wins over hold", b1(2, 1) == 6 && !b1_returned);
    reset(); dr_hold = 1; dr_core = 1; a1(3, 4, 48000);
    CHECK("core rewrite wins over hold", b1(2, 1) == 2 && !b1_returned);

    /* 11. hd_hold_ms: link reset in a DTS-HD start */
    reset(); a1(3, 202, 192000);
    CHECK("hold-over off: NO_AUDIO ends the route", a1(3, 1, 0) == 1 && dr_kind_raw() == K_NONE);
    reset(); dr_hd_hold_ms = 1500; a1(3, 202, 192000);
    fake_ns += 300000000UL;
    CHECK("hold-over: NO_AUDIO keeps DTS-HD", a1(3, 1, 0) == 1 && dr_kind_raw() == K_HD && dr_holdovers == 1);
    CHECK("hold-over: 202 at Fs 0 still 0x3f8", a1(3, 202, 0) == 0x3f8 && a2(3, 202, 0) == 0x3f8 && dr_kind_raw() == K_HD);
    CHECK("hold-over: no new start", dr_hd_seq == 1);
    fake_ns += 1000000000UL;
    CHECK("hold-over does not refresh: B1 still rewrites at 1.3 s", b1(2, 1) == 6);
    fake_ns += 300000000UL;   /* 1.6 s after the last real reading */
    CHECK("hold-over ends after hd_hold_ms", a1(3, 202, 0) == 202 && dr_kind_raw() == K_NONE);
    reset(); dr_hd_hold_ms = 1500; a1(3, 202, 192000);
    CHECK("hold-over never covers PCM", a1(3, 2, 48000) == 2 && dr_kind_raw() == K_NONE);
    reset(); dr_hd_hold_ms = 1500; a1(3, 202, 192000);
    CHECK("hold-over never covers TrueHD", a1(3, 16, 192000) == 16 && dr_kind_raw() == K_NONE);
    reset(); dr_hd_hold_ms = 1500;
    CHECK("hold-over needs a DTS-HD route", a1(3, 1, 0) == 1 && dr_kind_raw() == K_NONE && dr_holdovers == 0);
    reset(); dr_hd_hold_ms = 1500; a1(3, 202, 192000); a1(3, 1, 0);
    CHECK("real DTS-HD after the reset: same route, clock restarted", a1(3, 202, 192000) == 0x3f8 && dr_hd_seq == 1);

    /* 12. BRK handler: B1 hold returns to the caller with x0 = 0; every other hit resumes in its slot */
    reset(); dr_hold = 1;
    { u64 req[16] = {0}; struct target_pt_regs r = {0};
      req[0x48 / 8] = 2; req[0x50 / 8] = 1;
      r.regs[1] = (u64)req; r.regs[0] = 77; r.regs[30] = 0xabc0; r.pc = 0x3000; r.pstate = 5;
      CHECK("BRK: hold -> handled", dr_break(&r, DR_BRK_ESR) == 0);
      CHECK("BRK: hold -> pc = lr, x0 = 0", r.pc == 0xabc0 && r.regs[0] == 0);
      req[0x50 / 8] = 5; r.regs[0] = 77; r.pc = 0x3000;
      dr_break(&r, DR_BRK_ESR);
      CHECK("BRK: no hold -> slot, x0 kept", r.pc == (u64)dr_slots[HOOK_B1] && r.regs[0] == 77);
      r.pc = 0x1000; r.sp = (u64)frame; r.regs[22] = 3;
      dr_break(&r, DR_BRK_ESR);
      CHECK("BRK: A1 -> its slot", r.pc == (u64)dr_slots[HOOK_A1]);
      r.pc = 0x5000;
      CHECK("BRK: not our site -> not handled", dr_break(&r, DR_BRK_ESR) == 1 && r.pc == 0x5000);
      r.pc = 0x3000; req[0x50 / 8] = 1;
      CHECK("BRK: other ESR -> not handled", dr_break(&r, 0xf2000000U | 0x4c31U) == 1 && r.pc == 0x3000);
      r.pstate = 0;
      CHECK("BRK: from EL0 -> not handled", dr_break(&r, DR_BRK_ESR) == 1);
      r.pstate = 5; dr_armed = 2;
      CHECK("BRK: armed=2 -> slot, no hold", dr_break(&r, DR_BRK_ESR) == 0 && r.pc == (u64)dr_slots[HOOK_B1]);
      dr_armed = 1; }

    /* 13. stress on all cores */
    reset();
    log_kind = calloc((size_t)NT * PER + 2, 1);
    { pthread_t th[NT], mon;
      pthread_create(&mon, 0, monitor, 0);
      for (long i = 0; i < NT; i++) pthread_create(&th[i], 0, worker, (void *)i);
      go = 1;
      for (int i = 0; i < NT; i++) pthread_join(th[i], 0);
      stop_mon = 1; pthread_join(mon, 0);
      CHECK("stress: state holds the newest ticket", (u32)(dr_state >> 32) == dr_ticket);
      CHECK("stress: state kind = newest ticket's verdict", (u32)(dr_state & 3) == log_kind[dr_ticket]);
      CHECK("stress: published ticket never went backwards", mon_backwards == 0);
      printf("     stress: %u publishes, %u stale drops\n", dr_ticket, dr_stale_drops); }

    printf(fails ? "FAILED %d\n" : "ALL OK\n", fails);
    return fails != 0;
}
'''


def cut(src, name):
    """the function `name` from dts_route.c, verbatim (signature line to its closing brace)"""
    m = re.search(r'^static [^\n;]*\b%s\(.*?\n\{' % name, src, re.M | re.S)
    if not m:
        raise AssertionError('%s not found in dts_route.c' % name)
    i, depth = m.end() - 1, 0
    while True:
        c = src[i]
        depth += c == '{'
        depth -= c == '}'
        i += 1
        if depth == 0:
            return src[m.start():i] + '\n'


class DtsRouteDefaults(unittest.TestCase):
    def test_one_mode_defaults(self):
        """DESIGN.md 6: the module loads in the one always-on mode (core and es_label on), and the counters the runbook
        reads are exported read-only"""
        with open(SRC) as f:
            src = f.read()
        for name, value in (('dr_core', '1'), ('dr_es_label', '1'), ('dr_hd_lead_ms', '450'), ('dr_b1_mo0', '1'),
                            ('dr_b1_hd_ct', '6'), ('dr_fresh_ms', '2000')):
            self.assertRegex(src, r'static u32 %s = %s;' % (name, value), name)
        for name in ('dr_hra', 'dr_e1_type', 'dr_hd_hold_ms', 'dr_enabled'):
            self.assertRegex(src, r'static u32 %s;' % name, name + ' must default to 0')
        for param, var in (('route', 'dr_route'), ('hd_starts', 'dr_hd_seq'), ('core_starts', 'dr_core_seq')):
            self.assertRegex(src, r'\{"%s", &__this_module, &uint_ops, 0444, -1, 0, &%s\}' % (param, var), param)

    def test_tv_helper_on_is_auto(self):
        """`dts_route_tv.sh on` sets core=1 es_label=1; `on hd` is the DTS-HD-only rollback"""
        sh = os.path.join(ROOT, 'tv', 'dts_route_tv.sh')
        with open(sh) as f:
            body = f.read()
        on = body[body.index('\non)'):]
        on = on[:on.index(';;\n', on.index('esac')) + 3]
        self.assertIn('shift; c=1; e=1', on)
        self.assertRegex(on, r'hd\) c=0; e=0 ;;')
        self.assertIn('echo $c > $P/core; echo $e > $P/es_label; echo 1 > $P/enabled', on)


@unittest.skipUnless(shutil.which('cc'), 'cc missing')
class DtsRouteState(unittest.TestCase):
    def test_route_state(self):
        with open(SRC) as f:
            src = f.read()
        body = STUBS + ''.join(cut(src, f) for f in FUNCS) + DRIVER
        with tempfile.TemporaryDirectory() as d:
            c, exe = os.path.join(d, 't.c'), os.path.join(d, 't')
            with open(c, 'w') as f:
                f.write(body)
            b = subprocess.run(['cc', '-std=gnu11', '-O2', '-Wall', '-Werror', '-Wno-unused-function', '-Wno-unused-variable', '-pthread',
                                '-o', exe, c], capture_output=True, text=True)
            self.assertEqual(b.returncode, 0, b.stderr)
            r = subprocess.run([exe], capture_output=True, text=True, timeout=300)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('ALL OK', r.stdout)


if __name__ == '__main__':
    unittest.main()
