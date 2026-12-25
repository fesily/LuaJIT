/* Uncommon x64 scalar copies. Stage partial register moves in the SysV x64
** red zone [rsp-8] so RSP stays constant and unwind info remains exact.
** XMM upper halves are not live at scalar trace entries. */
static void emit_side_copy(ASMState *as, IRIns *ir, unsigned src,
                          unsigned dst, int partial)
{
  int sr = src < SIDE_MEM, dr = dst < SIDE_MEM;
  IRIns whole;
  Reg a = (Reg)(src/2), b = (Reg)(dst/2);
  Reg t = RID_XMM15, save = RID_XMM14;
  int wide = !partial && irt_is64(ir->t);
  int so = sr ? -8 + 4*(int)(src&1) : SIDE_OFS(src);
  int dofs = dr ? -8 + 4*(int)(dst&1) : SIDE_OFS(dst);
  if (dr && !irt_is64(ir->t)) {
    whole = *ir;
    whole.t.irt = dst/2 < RID_MIN_FPR ? IRT_I64 : IRT_NUM;
    ir = &whole;
  }
  /* Do not borrow a source or destination. Backward emission. */
  while (t == a || t == b) t--;
  save = t-1;
  while (save == a || save == b) save--;
  emit_rr(as, XO_0f(12), t, save);  /* movhlps */
  if (dr) emit_spload(as, ir, b, -8);
  emit_rmro(as, wide ? XO_MOVSDto : XO_MOVSSto, t, RID_ESP, dofs);
  if (dr) emit_spstore(as, ir, b, -8);
  emit_rmro(as, wide ? XO_MOVSD : XO_MOVSS, t, RID_ESP, so);
  if (sr) emit_spstore(as, ir, a, -8);
  emit_rr(as, XO_0f(16), save, t);  /* movlhps */
}
