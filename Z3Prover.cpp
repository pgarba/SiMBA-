#include <chrono>
#include "Z3Prover.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>

#include "ShuttingYard.h"

#include "llvm/IR/Type.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/CommandLine.h"

extern llvm::cl::OptionCategory SiMBAOpt;

llvm::cl::opt<bool> PrintSMT(
    "print-smt", llvm::cl::Optional,
    llvm::cl::desc("Print SMT2 formula for debugging purposes"),
    llvm::cl::value_desc("print-smt"), llvm::cl::init(false),
    llvm::cl::cat(SiMBAOpt));

// Timeout in seconds. Bounds the Z3 solver (passed to Z3 in milliseconds)
// and, since Phase 9, also bounds the selected MBA simplifier (see
// SimplifierRouter.cpp: the GeneralSimplifier deadline + Python subprocess).
llvm::cl::opt<int> timeout(
    "timeout", llvm::cl::Optional,
    llvm::cl::desc("Timeout in seconds for the Z3 solver / simplifiers "
                  "(Default 30)"),
    llvm::cl::value_desc("timeout"), llvm::cl::init(5),
    llvm::cl::cat(SiMBAOpt));

// Accept unknown as unsat
llvm::cl::opt<bool> AcceptUnknown(
    "accept-unknown", llvm::cl::Optional,
    llvm::cl::desc("Accept unknown as unsat (Needed on timeout)"),
    llvm::cl::value_desc("accept-unknown"), llvm::cl::init(false),
    llvm::cl::cat(SiMBAOpt));

// Global solver to speed up things.
//
// This is only ever valid for the one z3::context it was built from: a
// Z3_solver handle is scoped to its context, and ~solver calls back into
// that context to drop its reference. So this pointer must never outlive
// that context, and must never be handed a conjecture from a different
// one. Both are easy to get wrong from the outside - LLVMParser owns the
// context this normally runs against (Z3CtxGlobal) and can recreate it -
// hence resetZ3Solver/abandonZ3Solver for the owner to call, plus the
// context check in prove() below as a backstop for any caller that brings
// its own context (proveReplacement does).
//
// Getting it wrong is not a graceful failure: calling Z3_solver_reset /
// Z3_solver_assert through a stale handle writes into a freed context and
// corrupts Z3's heap, which then surfaces much later and somewhere else
// entirely - typically an access violation inside Z3_inc_ref, or inside
// Z3_del_context on the next context teardown.
//
// Thread safety: simplify() may run on several threads at once (an MLIR pass
// manager simplifies functions in parallel), and a Z3 context or solver must
// not be used by two threads at the same time. So the cached solver, the
// prover's context and the per-check verdict/budget are per thread.
thread_local z3::solver *Solver = nullptr;

// Global Z3 context for proveReplacement(). Creating a fresh z3::context per
// call is expensive (it allocates the Z3 kernel, sorts, etc.); with the QF_BV
// logic the solve itself is sub-millisecond, so context creation dominates.
// Cache one context for the whole process, like LLVMParser's Z3CtxGlobal.
//
// prove() already handles context switching: if the cached Solver belongs to a
// different context than the conjecture, it resets the solver. So a global
// context here is safe even when prove() is also called from LLVMParser with
// its own Z3CtxGlobal.
static thread_local z3::context *ProverCtx = nullptr;

// Frees this thread's solver and context when the thread ends (the solver
// first; one cached for another owner's context is left to that owner).
struct ProverThreadCleanup {
  ~ProverThreadCleanup() {
    if (Solver && ProverCtx && &Solver->ctx() == ProverCtx) {
      delete Solver;
      Solver = nullptr;
    }
    if (!Solver) {
      delete ProverCtx;
      ProverCtx = nullptr;
    }
  }
};

static z3::context &getProverCtx() {
  static thread_local ProverThreadCleanup Cleanup;
  (void)Cleanup;
  if (!ProverCtx)
    ProverCtx = new z3::context;
  return *ProverCtx;
}

void resetZ3Solver() {
  delete Solver;
  Solver = nullptr;
}

void abandonZ3Solver() { Solver = nullptr; }

// Work budget per check (see prove()).
// ProverRlimitDivisor scales it down for a candidate that is likely to
// end unknown (see verify()); LastProveVerdict: 0 proved, 1 refuted,
// 2 unknown, for the last prove().
thread_local unsigned ProverRlimitDivisor = 1;
thread_local int LastProveVerdict = 0;
static unsigned proverRlimit() {
  return (unsigned)timeout * 3000u * 1000u /
         (ProverRlimitDivisor ? ProverRlimitDivisor : 1);
}

// Multiplication by a constant, abstracted for a cheap first attempt.
//
// Candidates from MBA-obfuscated code often look like
//   (x | 153237471) + (x & 153237470) == (a & 0x7fff...ffff) * 1234 + 153237471
// with x = a * 1234 (sample-normal 0x14001a017). Both sides are equal - x is
// even, and bit 63 of a does not change a*1234 mod 2^64 - but Z3 compares
// two 64-bit multiplier circuits and gives up (unknown after the full
// budget, 3-6 s each; 30 s standalone). Replacing every t*C by one fresh
// variable per (t, C), constrained to have ctz(C) low zero bits, proves the
// same query in milliseconds. The rewrite over-approximates (the fresh
// variable may take any value t*C can, and more), so unsat for it means
// unsat for the original; anything else falls back to the original query.
//   - (t & M) * C is keyed like t * C when the bits M clears are all at or
//     above w - ctz(C): they contribute multiples of 2^w.
//   - t * C and t * -C share a variable (the second as its negation).
// SIMBA_NO_MUL_ABSTRACTION=1 disables it.
namespace {
struct MulAbstraction {
  z3::context &c;
  z3::expr_vector Side;
  std::map<unsigned, z3::expr> Done;  // AST id -> rewritten
  std::map<std::tuple<unsigned, uint64_t, unsigned>, z3::expr> Vars;
  unsigned Count = 0;

  explicit MulAbstraction(z3::context &c) : c(c), Side(c) {}

  static bool numeral64(const z3::expr &E, uint64_t &V) {
    return E.is_numeral() && E.is_bv() && E.get_sort().bv_size() <= 64 &&
           E.is_numeral_u64(V);
  }

  z3::expr mul(z3::expr T, uint64_t C, unsigned W) {
    uint64_t Mask = W == 64 ? ~0ull : ((1ull << W) - 1);
    C &= Mask;
    if (C == 0) return c.bv_val(0, W);
    unsigned TZ = __builtin_ctzll(C);
    // Drop masks that only clear bits the product cannot see.
    uint64_t Low = (W - TZ) >= 64 ? ~0ull : ((1ull << (W - TZ)) - 1);
    for (;;) {
      if (!(T.is_app() && T.decl().decl_kind() == Z3_OP_BAND &&
            T.num_args() == 2))
        break;
      uint64_t M;
      if (numeral64(T.arg(1), M) && (~M & Low & Mask) == 0)
        T = T.arg(0);
      else if (numeral64(T.arg(0), M) && (~M & Low & Mask) == 0)
        T = T.arg(1);
      else
        break;
    }
    uint64_t Neg = (0 - C) & Mask;
    bool Negate = Neg < C;
    uint64_t Key = Negate ? Neg : C;
    auto K = std::make_tuple(T.id(), Key, W);
    auto It = Vars.find(K);
    if (It == Vars.end()) {
      z3::expr X =
          c.bv_const(("__simba_mul" + std::to_string(Count++)).c_str(), W);
      if (TZ) Side.push_back(X.extract(TZ - 1, 0) == c.bv_val(0, TZ));
      It = Vars.emplace(K, X).first;
    }
    return Negate ? -It->second : It->second;
  }

  z3::expr rewrite(const z3::expr &E) {
    if (!E.is_app()) return E;
    auto D = Done.find(E.id());
    if (D != Done.end()) return D->second;
    z3::expr_vector Args(c);
    bool Changed = false;
    for (unsigned I = 0; I < E.num_args(); ++I) {
      z3::expr A = rewrite(E.arg(I));
      Changed |= !z3::eq(A, E.arg(I));
      Args.push_back(A);
    }
    z3::expr R = Changed ? E.decl()(Args) : E;
    if (R.decl().decl_kind() == Z3_OP_BMUL && R.num_args() == 2) {
      uint64_t C;
      unsigned W = R.get_sort().bv_size();
      if (numeral64(R.arg(1), C) && !R.arg(0).is_numeral())
        R = mul(R.arg(0), C, W);
      else if (numeral64(R.arg(0), C) && !R.arg(1).is_numeral())
        R = mul(R.arg(1), C, W);
    }
    Done.emplace(E.id(), R);
    return R;
  }
};
}  // namespace

static bool proveAbstracted(z3::solver &S, const z3::expr &Conjecture,
                            unsigned Rlimit) {
  static const bool Off = getenv("SIMBA_NO_MUL_ABSTRACTION") != nullptr;
  if (Off) return false;
  MulAbstraction A(Conjecture.ctx());
  z3::expr R = A.rewrite(Conjecture);
  if (A.Count == 0) return false;
  S.reset();
  S.set("rlimit", Rlimit);
  S.add(R);
  for (unsigned I = 0; I < A.Side.size(); ++I) S.add(A.Side[I]);
  auto T0 = std::chrono::steady_clock::now();
  bool Unsat = S.check() == z3::unsat;
  if (getenv("SIMBA_RLIMIT_STATS"))
    fprintf(stderr, "[z3-mulabs] vars=%u unsat=%d ms=%.3f\n", A.Count,
            (int)Unsat,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - T0).count());
  return Unsat;
}

bool prove(z3::expr conjecture) {
  z3::context &c = conjecture.ctx();
  LastProveVerdict = 0;

  // A solver cached from another (still live) context cannot be reused for
  // this conjecture - drop it and build one for the right context.
  if (Solver && &Solver->ctx() != &c) {
    resetZ3Solver();
  }

  // Create new solver if needed
  if (!Solver) {
    // Bound Z3 by work (rlimit), not wall-clock time: a timeout made the
    // verdict depend on machine load - the same proof succeeded on an idle
    // machine and came back unknown under a parallel batch - so lifts were
    // not reproducible. ~3000 rlimit units per ms on the hard QF_BV checks,
    // so -timeout keeps roughly its old meaning; the wall-clock limit stays
    // as a safety net only (12x). Global, so every solver created later
    // (Saturn's SymLLVM included) gets the same bounds.
    // Z3's global parameters are process-wide: set them once, not from
    // every thread that creates its solver (each check sets its own limits
    // on the solver below anyway).
    static std::once_flag GlobalParams;
    std::call_once(GlobalParams, [] {
      Z3_global_param_set("rlimit", std::to_string(proverRlimit()).c_str());
      Z3_global_param_set("timeout", std::to_string(timeout * 12000).c_str());
    });

    // Use the QF_BV (quantifier-free bit-vector) logic instead of the old
    // `simplify & bit-blast & smt` pipeline. The bit-blast tactic converts
    // bit-vector ops to boolean circuits and solves with a SAT solver, which
    // is exponential in the bit width for multiplication-heavy expressions
    // (timeouts at 32/64-bit). QF_BV uses word-level reasoning and solves the
    // same expressions in sub-millisecond time (see plans/Z3_SPEEDUP_PLAN.md
    // for the measured 10,000-60,000x speedup).
    //
    // model=false: we only need sat/unsat, not a model. proof=false is the
    // default but is set explicitly for clarity.
    Solver = new z3::solver(c, "QF_BV");
    Solver->set("model", false);
    Solver->set("proof", false);
  }

  // Cheap first attempt (a tenth of the budget); see MulAbstraction.
  if (proveAbstracted(*Solver, conjecture, proverRlimit() / 10)) return true;

  // reset and add
  Solver->reset();
  // The global "timeout" parameter above is only read when a solver is
  // created and is not honoured by every QF_BV tactic: verify() sat in the
  // SAT core for minutes on a hard nonlinear candidate (Civ7 0x14049C050).
  // Bound every check explicitly; a timeout yields unknown, which is
  // rejected unless -accept-unknown is given.
  Solver->set("rlimit", proverRlimit());
  Solver->set("timeout", (unsigned)(timeout * 12000));
  Solver->add(conjecture);

  if (PrintSMT || (getenv("SIMBA_PRINT_SMT") != nullptr)) {
    llvm::outs() << "[SMT2 Start]\n" << Solver->to_smt2() << "[SMT2 End]\n";
  }

  static const bool RlimitStats = getenv("SIMBA_RLIMIT_STATS") != nullptr;
  auto StatT0 = std::chrono::steady_clock::now();
  auto R = Solver->check();
  LastProveVerdict = R == z3::unsat ? 0 : R == z3::sat ? 1 : 2;
  if (R == z3::unknown && getenv("SATURN_DEBUG_LIMITS"))
    fprintf(stderr, "[limit] SiMBA Z3 unknown: %s\n",
            Solver->reason_unknown().c_str());
  if (RlimitStats) {
    double Rl = 0;
    z3::stats St = Solver->statistics();
    for (unsigned i = 0; i < St.size(); i++)
      if (St.key(i) == "rlimit count")
        Rl = St.is_uint(i) ? St.uint_value(i) : St.double_value(i);
    fprintf(stderr, "[z3-rlimit] rlimit=%.0f ms=%.3f res=%d\n", Rl,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - StatT0).count(),
            (int)R);
  }
  if (R == z3::unsat) {
    return true;
  } else if (R == z3::unknown) {
    // Accept unknown as true
    if (AcceptUnknown) {
      return true;
    }
    return false;
  } else {
    return false;
  }
}

bool proveReplacement(const LSiMBA::MBA::Node &expr0,
                      const LSiMBA::MBA::Node &expr1, int BitWidth,
                      std::vector<std::string> &Variables) {
  LSiMBA::MBA::Tokens t0, t1;
  LSiMBA::MBA::treeTokens(expr0, t0);
  LSiMBA::MBA::treeTokens(expr1, t1);
  return proveReplacement(t0, t1, BitWidth, Variables);
}

bool proveReplacement(const LSiMBA::MBA::Tokens &expr0,
                      const LSiMBA::MBA::Tokens &expr1, int BitWidth,
                      std::vector<std::string> &Variables) {
  // As below, with the terms built from the tokens.
  z3::context &Z3Ctx = getProverCtx();
  std::map<std::string, z3::expr *> VarMap;
  std::map<std::string, llvm::Type *> VarTypes;
  bool Result = false;
  try {
    auto Z3Exp0 =
        getZ3ExprFromTokens(Z3Ctx, expr0, BitWidth, Variables, VarTypes, VarMap);
    auto Z3Exp1 =
        getZ3ExprFromTokens(Z3Ctx, expr1, BitWidth, Variables, VarTypes, VarMap);
    Result = prove(((Z3Exp0 != Z3Exp1)));
  } catch (const z3::exception &E) {
    Result = false;
  }
  for (auto v : VarMap) {
    delete v.second;
  }
  return Result;
}

bool proveReplacement(std::string &expr0, std::string &expr1, int BitWidth,
                      std::vector<std::string> &Variables) {
  // Use the cached global context (see getProverCtx) instead of creating a
  // fresh one per call - context creation is expensive and now dominates the
  // sub-millisecond QF_BV solve.
  z3::context &Z3Ctx = getProverCtx();

  // Get Expressions
  std::map<std::string, z3::expr *> VarMap;
  std::map<std::string, llvm::Type *> VarTypes;

  // A z3::exception (e.g. a sort mismatch on an operator the backend does
  // not model) used to escape uncaught and abort the whole lift. Treat it as
  // "not proven": the candidate is rejected and the original kept.
  bool Result = false;
  try {
    auto Z3Exp0 = getZ3ExprFromString(Z3Ctx, expr0, BitWidth, Variables,
                                      VarTypes, VarMap);
    auto Z3Exp1 = getZ3ExprFromString(Z3Ctx, expr1, BitWidth, Variables,
                                      VarTypes, VarMap);
    Result = prove(((Z3Exp0 != Z3Exp1)));
  } catch (const z3::exception &E) {
    Result = false;
  }

  // Clean up variables (the z3::expr handles belong to the global context,
  // which outlives them; dropping the local references is enough).
  for (auto v : VarMap) {
    delete v.second;
  }

  // The cached solver now belongs to the global context, which stays alive -
  // no need to reset it (unlike the old per-call local context).

  return Result;
}