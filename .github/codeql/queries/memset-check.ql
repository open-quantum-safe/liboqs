/**
 * @name Dead-store memset on potentially sensitive buffer
 * @description Calls to memset(..., 0, ...) whose target buffer is never read
 *              before leaving scope or being freed may be eliminated by the
 *              compiler. Use OQS_MEM_cleanse or OQS_MEM_secure_free instead,
 *              or add the comment "IGNORE memset-check" to the call's line.
 * @kind problem
 * @problem.severity warning
 * @precision high
 * @id liboqs/memset-dead-store
 * @tags security
 *       correctness
 */

import cpp
import semmle.code.cpp.valuenumbering.HashCons

/** Holds if `f` is imported upstream or XKCP code managed outside liboqs. */
predicate isIgnoredPath(File f) {
  exists(string p | p = f.getRelativePath() |
    p.regexpMatch("^src/(kem|sig)/[^/]+/[^/]+/.*") or
    p.regexpMatch("^src/common/sha3/xkcp_low/.*")
  )
}

class MemsetCall extends FunctionCall {
  MemsetCall() {
    this.getTarget().hasGlobalName("memset") and
    this.getArgument(1).getValue() = "0"
  }
}

/** Strips casts, address-of, pointer arithmetic, and array indexing. */
Expr unwrapBufferExpr(Expr e) {
  if e instanceof Conversion
  then result = unwrapBufferExpr(e.(Conversion).getExpr())
  else
    if e instanceof AddressOfExpr
    then result = unwrapBufferExpr(e.(AddressOfExpr).getOperand())
    else
      if e instanceof PointerAddExpr
      then result = unwrapBufferExpr(e.(PointerAddExpr).getLeftOperand())
      else
        if e instanceof PointerSubExpr
        then result = unwrapBufferExpr(e.(PointerSubExpr).getLeftOperand())
        else
          if e instanceof ArrayExpr
          then result = unwrapBufferExpr(e.(ArrayExpr).getArrayBase())
          else result = e
}

/** Strips all wrappers including non-pointer struct field accesses to find the root variable. */
Expr unwrapToRootVar(Expr e) {
  exists(Expr u | u = unwrapBufferExpr(e) |
    if u instanceof FieldAccess and not u instanceof PointerFieldAccess
    then result = unwrapToRootVar(u.(FieldAccess).getQualifier())
    else result = u
  )
}

/** Holds if `v` is a non-pointer automatic local variable whose storage ends on scope exit. */
predicate isLocalNonPointerVar(MemsetCall call, LocalScopeVariable v) {
  not unwrapBufferExpr(call.getArgument(0)).getUnspecifiedType() instanceof PointerType and
  v = unwrapToRootVar(call.getArgument(0)).(VariableAccess).getTarget() and
  not v instanceof Parameter and
  not v.isStatic() and
  not v.getUnspecifiedType() instanceof PointerType
}

/** Holds if `e` is only a NULL check or boolean truthiness test on a pointer. */
predicate isNullTest(Expr e) {
  exists(EqualityOperation eq |
    eq.getAnOperand() = e and
    eq.getAnOperand().getValue() = "0"
  )
  or
  exists(NotExpr n | n.getOperand() = e)
  or
  e.getFullyConverted().isCondition()
}

/** Holds if `e` is passed as the pointer argument to an insecure deallocator. */
predicate isInsecureFreeArg(Expr e) {
  exists(FunctionCall f |
    f.getTarget().hasGlobalName(["free", "OQS_MEM_insecure_free", "OQS_MEM_aligned_free"]) and
    f.getArgument(0) = e
  )
}

/** Holds if `e` is passed to a cleansing or secure-free function. */
predicate isSecureCleanseArg(Expr e) {
  exists(FunctionCall f |
    f.getTarget().hasGlobalName(["OQS_MEM_cleanse", "OQS_MEM_secure_free", "OQS_MEM_aligned_secure_free"]) and
    f.getArgument(0) = e
  )
}

/**
 * Holds if `e` reads or exposes the storage written by `call` for local variable `v`.
 * Excludes writes directly overwriting `v` and ignores accesses to unrelated fields
 * of a struct when `call` only zeroed a single field.
 */
predicate isLiveUseOfLocal(MemsetCall call, LocalScopeVariable v, Expr e) {
  exists(VariableAccess va | va = e and va.getTarget() = v |
    not va.getParent*() = call and
    not va = any(AssignExpr a).getLValue() and
    not isInsecureFreeArg(va) and
    // If call targeted a specific struct field s.f, reading s.other_field does not read s.f.
    (
      not unwrapBufferExpr(call.getArgument(0)) instanceof FieldAccess
      or
      exists(FieldAccess targetFa |
        targetFa = unwrapBufferExpr(call.getArgument(0)) and
        not targetFa instanceof PointerFieldAccess
      |
        not va.getParent() instanceof FieldAccess
        or
        va.getParent().(FieldAccess).getTarget() = targetFa.getTarget()
      )
    )
  )
}

/** Holds if `n` stops dead-store reachability for local variable `v` (scope re-entry or cleanse). */
predicate isLocalBarrier(MemsetCall call, LocalScopeVariable v, ControlFlowNode n) {
  exists(DeclStmt d | d = n | d.getADeclaration() = v)
  or
  isLiveUseOfLocal(call, v, n)
  or
  exists(Expr e | e = n |
    isSecureCleanseArg(e) and
    unwrapToRootVar(e).(VariableAccess).getTarget() = v
  )
}

/** Gets a CFG node reachable after `call` without hitting a live use or scope re-entry of `v`. */
ControlFlowNode reachableAfterLocal(MemsetCall call, LocalScopeVariable v) {
  result = call.getASuccessor()
  or
  exists(ControlFlowNode prev |
    prev = reachableAfterLocal(call, v) and
    not isLocalBarrier(call, v, prev) and
    result = prev.getASuccessor()
  )
}

/** Holds if `e` reads or exposes the buffer pointed to by `dst`. */
predicate isLiveUseOfPtr(MemsetCall call, Expr dst, Expr e) {
  hashCons(e) = hashCons(dst) and
  e.getEnclosingFunction() = call.getEnclosingFunction() and
  not e.getParent*() = call and
  not isNullTest(e) and
  not e = any(AssignExpr a).getLValue() and
  not isInsecureFreeArg(e) and
  not isSecureCleanseArg(e)
}

/** Holds if `n` stops reachability from `call` toward an insecure free of `dst`. */
predicate isPtrBarrier(MemsetCall call, Expr dst, ControlFlowNode n) {
  isLiveUseOfPtr(call, dst, n)
  or
  exists(AssignExpr a | a = n |
    hashCons(a.getLValue()) = hashCons(dst) and
    a.getEnclosingFunction() = call.getEnclosingFunction()
  )
  or
  exists(Expr e | e = n |
    isSecureCleanseArg(e) and
    hashCons(e) = hashCons(dst)
  )
}

/** Gets a CFG node reachable after `call` without a live use or overwrite of `dst`. */
ControlFlowNode reachableAfterPtr(MemsetCall call, Expr dst) {
  result = call.getASuccessor()
  or
  exists(ControlFlowNode prev |
    prev = reachableAfterPtr(call, dst) and
    not isPtrBarrier(call, dst, prev) and
    result = prev.getASuccessor()
  )
}

/** Holds if `call`'s line opts out with an "IGNORE memset-check" comment. */
predicate isIgnored(MemsetCall call) {
  exists(Comment c |
    c.getFile() = call.getFile() and
    c.getLocation().getStartLine() = call.getLocation().getStartLine() and
    c.getContents().matches("%IGNORE memset-check%")
  )
}

from MemsetCall call, string reason
where
  not isIgnored(call) and
  not isIgnoredPath(call.getFile()) and
  (
    exists(LocalScopeVariable v |
      isLocalNonPointerVar(call, v) and
      not isLiveUseOfLocal(call, v, reachableAfterLocal(call, v)) and
      reason = "Target buffer '" + v.getName() + "' is never read after memset()"
    )
    or
    exists(Expr dst, Expr freed |
      dst = unwrapBufferExpr(call.getArgument(0)) and
      isInsecureFreeArg(freed) and
      hashCons(freed) = hashCons(dst) and
      freed = reachableAfterPtr(call, dst) and
      reason = "Target buffer is passed to " + freed.getParent().(FunctionCall).getTarget().getName() + "() after memset() without being read"
    )
  )
select call,
  reason +
    "; the compiler may optimize away memset(). Use OQS_MEM_cleanse() or OQS_MEM_secure_free(), " +
    "or add '// IGNORE memset-check' if this is not sensitive data."
