/* tools/mk-ath12k.sh 11n (2026-11-10): at the first wedge, what the chip and the firmware's own memory say about why.
 * (1) the boot interface's error registers and the MHI status; (2) text the firmware WROTE into its writable memory in our RAM
 * (QMI segments: in the image segment, strings that differ from the firmware file at the same offset; elsewhere every string);
 * (3) the RAM dump (RDDM) forced and downloaded (boot-arg nw_rddm, default 1), its strings that look like an error report.
 * Every line starts "dump:" and goes to the loader's log (hakios.nw.c). */
int hakios_dada_wifi_rddm(void);
static int dump_printable(u8 c) { return c >= 0x20 && c < 0x7f; }
static int dump_keyword(const char *s) {
  static const char *const k[] = { "ERR", "err", "Err", "atal", "ATAL", "ssert", "SSERT", "xcept", "XCEPT", "bort", ".c:", ".c ", ".c,",
                                   ".cpp", "fail", "FAIL", "rash", "anic", "PC", "pc=", "LR", "line", "wdog", "atchdog", "imeout", NULL };
  for (int i = 0; k[i]; i++) if (has_text(s, k[i])) return 1;
  return 0; }
/* strings of 10+ printable characters ended by a NUL or a newline; with fw, only those that differ from the file at the same offset;
 * with kw, only those that look like an error report */
static int dump_strings(const char *what, int idx, const u8 *p, size_t n, const u8 *fw, size_t fwn, int kw, int most) {
  int shown = 0;
  for (size_t i = 0; i < n && shown < most; ) {
    size_t j = i; while (j < n && dump_printable(p[j])) j++;
    if (j - i >= 10 && (j == n || p[j] == 0 || p[j] == '\n' || p[j] == '\r')) {
      char b[124]; size_t m = j - i < 120 ? j - i : 120; memcpy(b, p + i, m); b[m] = 0;
      int same = fw && j <= fwn && !memcmp(p + i, fw + i, j - i);
      if (!same && (!kw || dump_keyword(b))) { lx_log(3, "dump: %s%d +%zx: %s", what, idx, i, b); shown++; }
    }
    i = j + 1;
  }
  return shown; }
static void crash_look(struct ath12k_base *ab) {
  struct mhi_controller *mc = ath12k_pci_priv(ab)->mhi_ctrl;
  if (mc->bhi) lx_log(3, "dump: bhi execenv %x status %x errcode %x errdbg %x %x %x", readl(mc->bhi + 0x28), readl(mc->bhi + 0x2c),
                      readl(mc->bhi + 0x30), readl(mc->bhi + 0x34), readl(mc->bhi + 0x38), readl(mc->bhi + 0x3c));
  if (mc->regs) lx_log(3, "dump: mhi status %x ctrl %x, ee %d state %d pm %x", readl(mc->regs + 0x48), readl(mc->regs + 0x38), mc->ee,
                       mc->dev_state, mc->pm_state);
  /* the firmware's own hang record: cnss2's target capability on this phone says "Hang event params, Length: 0x180, Offset
   * Address: 0x1ec000" (in the DDR segment, type 1); ath12k does not parse it. Rows that are not all zero, 32 bytes each. */
  for (int i = 0; i < ab->qmi.mem_seg_count; i++) {
    struct target_mem_chunk *c = &ab->qmi.target_mem[i];
    if (c->type != 1 || !c->v.addr || c->size < 0x1ec000 + 0x180) continue;
    const u32 *h = (const u32 *)((const u8 *)c->v.addr + 0x1ec000); int rows = 0;
    for (int r = 0; r < 0x180 / 32; r++) {
      const u32 *w = h + r * 8; u32 any = 0; for (int k = 0; k < 8; k++) any |= w[k];
      if (!any) continue;
      rows++;
      lx_log(3, "dump: hang record +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", r * 32, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    lx_log(3, "dump: hang record (segment %d +0x1ec000): %d of 12 rows not zero", i, rows);
  }
  const u8 *fw = NULL; size_t fwn = 0;
  if (lx_plat->fw_get("amss.bin", &fw, &fwn)) fw = NULL;
  int left = 80;
  for (int i = 0; i < ab->qmi.mem_seg_count && left > 0; i++) {
    struct target_mem_chunk *c = &ab->qmi.target_mem[i];
    if (!c->v.addr) continue;
    left -= dump_strings("seg", i, c->v.addr, c->size, c->type == 1 ? fw : NULL, fwn, c->type != 1, left);
  }
  if (!hakios_dada_wifi_rddm() || !mc->rddm_image) { lx_log(3, "dump: no RAM dump (nw_rddm=0 or no rddm image)"); return; }
  set_bit(ATH12K_FLAG_UNREGISTERING, &ab->dev_flags);   /* the RDDM callback must not start a reset under us */
  int r = mhi_force_rddm_mode(mc);
  lx_log(3, "dump: RAM dump asked: %d, ee %d", r, mc->ee);
  if (r) {   /* too stuck to answer MHI: the chip's crash line (host SOL), as cnss2 does (hakios.nw.c also scans the memory) */
    extern void hakios_dada_wifi_sol_now(void);
    hakios_dada_wifi_sol_now();
    lx_log(3, "dump: after SOL: bhi execenv %x errcode %x errdbg %x %x %x; mhi status %x, ee %d", readl(mc->bhi + 0x28),
           readl(mc->bhi + 0x30), readl(mc->bhi + 0x34), readl(mc->bhi + 0x38), readl(mc->bhi + 0x3c), readl(mc->regs + 0x48), mc->ee);
  }
  int d = mhi_download_rddm_image(mc, false);
  struct image_info *im = mc->rddm_image;
  lx_log(3, "dump: RAM dump download: %d (%u pieces)", d, im->entries);
  if (!d) {
    left = 150;
    for (u32 s = 0; s + 1 < im->entries && left > 0; s++)
      left -= dump_strings("rddm", (int)s, im->mhi_buf[s].buf, im->mhi_buf[s].len, NULL, 0, 1, left);
  }
  lx_log(3, "dump: end");
  clear_bit(ATH12K_FLAG_UNREGISTERING, &ab->dev_flags); }
