// simba/Core.h implementation: expression trees over LSiMBA::MBA::Node and
// simplify() on top of the router and the native linear simplifier.
#include "simba/Core.h"
#include <functional>

#include "MBA/Node.h"
#include "MBA/Parser.h"
#include "Simplifier.h"
#include "SimplifierRouter.h"

#include "MBA/TreeText.h"
#include "MBA/Verify.h"
#include <z3++.h>
#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <map>
#include <optional>
#include <string>
#include <mutex>
#include <vector>
#include "MBAChecker.h"

#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

#include <cassert>
#include <cstdio>
#ifdef _WIN32
#include <io.h>
#define SIMBA_DUP _dup
#define SIMBA_DUP2 _dup2
#define SIMBA_CLOSE _close
#define SIMBA_OPEN_NULL() _open("NUL", _O_WRONLY)
#include <fcntl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#define SIMBA_DUP dup
#define SIMBA_DUP2 dup2
#define SIMBA_CLOSE close
#define SIMBA_OPEN_NULL() open("/dev/null", O_WRONLY)
#endif


using LSiMBA::MBA::Node;
using LSiMBA::MBA::NodeType;

namespace simba {

//===--- Expr --------------------------------------------------------------===//

Kind Expr::kind() const {
  switch (node->type) {
  case NodeType::CONSTANT: return Kind::Constant;
  case NodeType::VARIABLE: return Kind::Variable;
  case NodeType::POWER: return Kind::Pow;
  case NodeType::NEGATION: return Kind::Not;
  case NodeType::PRODUCT: return Kind::Mul;
  case NodeType::SUM: return Kind::Add;
  case NodeType::CONJUNCTION: return Kind::And;
  case NodeType::EXCL_DISJUNCTION: return Kind::Xor;
  case NodeType::INCL_DISJUNCTION: return Kind::Or;
  case NodeType::RSHIFT: return Kind::LShr;
  case NodeType::UDIV: return Kind::UDiv;
  case NodeType::UREM: return Kind::URem;
  }
  return Kind::Constant;
}

unsigned Expr::numOperands() const { return node->children.size(); }

Expr Expr::operand(unsigned i) const { return fromRaw(node->children[i]); }

llvm::APInt Expr::constant() const {
  return node->constant.zextOrTrunc(node->bitCount);
}

unsigned Expr::variable() const {
  if (node->vname.size() > 1 && node->vname[0] == 'x')
    return std::stoul(node->vname.substr(1));
  return node->vidx < 0 ? 0 : unsigned(node->vidx);
}

unsigned Expr::bitWidth() const { return node->bitCount; }

std::string Expr::str() const { return node->toString(); }

//===--- ExprBuilder -------------------------------------------------------===//

ExprBuilder::ExprBuilder(unsigned bitWidth) : width(bitWidth) {}

Expr ExprBuilder::constant(const llvm::APInt &v) {
  auto n = std::make_shared<Node>(NodeType::CONSTANT, width);
  n->constant = v.zextOrTrunc(width).zext(128);
  n->reduceConstant();
  return Expr::fromRaw(n);
}

Expr ExprBuilder::constant(uint64_t v) {
  return constant(llvm::APInt(width, v, /*isSigned=*/false,
                              /*implicitTrunc=*/true));
}

Expr ExprBuilder::variable(unsigned index) {
  auto n = std::make_shared<Node>(NodeType::VARIABLE, width);
  n->vname = "x" + std::to_string(index);
  return Expr::fromRaw(n);
}

static NodeType nodeType(Kind k) {
  switch (k) {
  case Kind::Add: return NodeType::SUM;
  case Kind::Mul: return NodeType::PRODUCT;
  case Kind::Pow: return NodeType::POWER;
  case Kind::Not: return NodeType::NEGATION;
  case Kind::And: return NodeType::CONJUNCTION;
  case Kind::Or: return NodeType::INCL_DISJUNCTION;
  case Kind::Xor: return NodeType::EXCL_DISJUNCTION;
  case Kind::LShr: return NodeType::RSHIFT;
  case Kind::UDiv: return NodeType::UDIV;
  case Kind::URem: return NodeType::UREM;
  case Kind::Constant: return NodeType::CONSTANT;
  case Kind::Variable: return NodeType::VARIABLE;
  }
  return NodeType::CONSTANT;
}

Expr ExprBuilder::binary(Kind k, Expr a, Expr b) {
  auto n = std::make_shared<Node>(nodeType(k), width);
  n->children = {a.raw(), b.raw()};
  return Expr::fromRaw(n);
}

Expr ExprBuilder::add(Expr a, Expr b) { return binary(Kind::Add, a, b); }
Expr ExprBuilder::mul(Expr a, Expr b) { return binary(Kind::Mul, a, b); }
Expr ExprBuilder::neg(Expr a) {
  return mul(constant(llvm::APInt::getAllOnes(width)), a);
}
Expr ExprBuilder::sub(Expr a, Expr b) { return add(a, neg(b)); }
Expr ExprBuilder::pow(Expr a, uint64_t e) {
  return binary(Kind::Pow, a, constant(e));
}
Expr ExprBuilder::bitNot(Expr a) {
  auto n = std::make_shared<Node>(NodeType::NEGATION, width);
  n->children = {a.raw()};
  return Expr::fromRaw(n);
}
Expr ExprBuilder::bitAnd(Expr a, Expr b) { return binary(Kind::And, a, b); }
Expr ExprBuilder::bitOr(Expr a, Expr b) { return binary(Kind::Or, a, b); }
Expr ExprBuilder::bitXor(Expr a, Expr b) { return binary(Kind::Xor, a, b); }
Expr ExprBuilder::shl(Expr a, unsigned amount) {
  return mul(constant(llvm::APInt::getOneBitSet(width, amount % width)), a);
}
Expr ExprBuilder::lshr(Expr a, Expr b) { return binary(Kind::LShr, a, b); }
Expr ExprBuilder::udiv(Expr a, Expr b) { return binary(Kind::UDiv, a, b); }
Expr ExprBuilder::urem(Expr a, Expr b) { return binary(Kind::URem, a, b); }

Expr ExprBuilder::import(const Expr &e) {
  switch (e.kind()) {
  case Kind::Constant: {
    llvm::APInt c = e.constant();
    return constant(c.sextOrTrunc(width));
  }
  case Kind::Variable:
    return variable(e.variable());
  case Kind::Not:
    return bitNot(import(e.operand(0)));
  default:
    break;
  }
  auto n = std::make_shared<Node>(nodeType(e.kind()), width);
  for (unsigned i = 0; i < e.numOperands(); ++i)
    n->children.push_back(import(e.operand(i)).raw());
  return Expr::fromRaw(n);
}

//===--- simplify ----------------------------------------------------------===//

namespace {
/// Sends stdout to the null device while the core runs (its simplifiers
/// report progress and diagnostics with printf).
///
/// File descriptor 1 belongs to the whole process, and simplify() may run on
/// several threads at once (an MLIR pass manager simplifies functions in
/// parallel). Each call saving and restoring fd 1 on its own would race: a
/// second call would save the already redirected descriptor and, restoring
/// last, leave stdout on the null device for good. So the silence is shared:
/// the first active call saves fd 1 and redirects it, the last one restores
/// it, under one mutex.
class Silence {
public:
  explicit Silence(bool on) : active(on) {
    if (!active)
      return;
    std::lock_guard<std::mutex> g(mu());
    if (depth()++ > 0)
      return; // already silenced by another active call
    std::fflush(stdout);
    llvm::outs().flush();
    saved() = SIMBA_DUP(1);
    int nul = SIMBA_OPEN_NULL();
    if (saved() < 0 || nul < 0) {
      if (nul >= 0)
        SIMBA_CLOSE(nul);
      if (saved() >= 0)
        SIMBA_CLOSE(saved());
      saved() = -1;
      return;
    }
    SIMBA_DUP2(nul, 1);
    SIMBA_CLOSE(nul);
  }
  ~Silence() {
    if (!active)
      return;
    std::lock_guard<std::mutex> g(mu());
    if (--depth() > 0 || saved() < 0)
      return;
    std::fflush(stdout);
    llvm::outs().flush();
    SIMBA_DUP2(saved(), 1);
    SIMBA_CLOSE(saved());
    saved() = -1;
  }
  Silence(const Silence &) = delete;
  Silence &operator=(const Silence &) = delete;

private:
  static std::mutex &mu() {
    static std::mutex m;
    return m;
  }
  static unsigned &depth() {
    static unsigned d = 0;
    return d;
  }
  static int &saved() {
    static int fd = -1;
    return fd;
  }
  bool active;
};

/// Selects SiMBA's simplifier route for one call, on this thread only (the
/// --simplifier option is process-wide; setting it per call raced when
/// simplify() ran on several threads).
struct RouteScope {
  explicit RouteScope(Route r) : scope(name(r)) {}
  static const char *name(Route r) {
    switch (r) {
    case Route::Auto: return "auto";
    case Route::Linear: return "native";
    case Route::General: return "general";
    case Route::Multibit: return "msimba";
    }
    return "auto";
  }
  LSiMBA::ScopedSimplifierChoice scope;
};
} // namespace

static Result simplifyRoute(const Expr &e, const Options &options) {
  Result r;
  if (!e) {
    r.status = Status::Unsupported;
    return r;
  }
  unsigned width = e.bitWidth();
  if (width == 0 || width > 64) {
    r.status = Status::Unsupported;
    return r;
  }
  // The tree goes through the router and the simplifiers as it is (they
  // copy what they change); the result is the tree the text result would
  // parse to.
  const std::shared_ptr<Node> &in = e.raw();
  std::shared_ptr<Node> out;
  Silence quiet(options.quiet);
  RouteScope scope(options.route);
  LSiMBA::RouteResult route = LSiMBA::RouteSimplifyTree(
      in, out, int(width), options.prove, /*fastCheck=*/true, options.parallel,
      /*autoFallback=*/false);

  switch (route) {
  case LSiMBA::RouteResult::SKIPPED:
    r.status = Status::Skipped;
    return r;
  case LSiMBA::RouteResult::FAILED:
    r.status = Status::NotSimplified;
    return r;
  case LSiMBA::RouteResult::INVALID:
    r.status = Status::Invalid;
    return r;
  case LSiMBA::RouteResult::SUCCESS:
    r.guarantee = options.prove ? Guarantee::Proven : Guarantee::Sampled;
    break;
  case LSiMBA::RouteResult::NATIVE: {
    // Linear MBA: the truth-table method is exact once the input is checked
    // to be linear.
    LSiMBA::MBAChecker checker;
    if (!checker.check_tree(*in)) {
      r.status = Status::NotSimplified;
      return r;
    }
    LSiMBA::Simplifier simplifier(int(width), options.parallel, in);
    if (!simplifier.simplify(out, options.prove, /*fastCheck=*/true) || !out) {
      r.status = Status::NotSimplified;
      return r;
    }
    r.guarantee = options.prove ? Guarantee::Proven : Guarantee::Construction;
    break;
  }
  }

  if (!out) {
    r.status = Status::Invalid;
    r.guarantee = Guarantee::None;
    return r;
  }
  r.status = Status::Simplified;
  r.expr = Expr::fromRaw(out);
  return r;
}

namespace {
/// The largest variable index in `e` plus one.
unsigned variableBound(const Expr &e) {
  if (e.kind() == Kind::Variable)
    return e.variable() + 1;
  unsigned m = 0;
  for (unsigned i = 0; i < e.numOperands(); ++i)
    m = std::max(m, variableBound(e.operand(i)));
  return m;
}

/// `e` rebuilt bottom-up with `leaf` deciding each node first (a non-null
/// result replaces the node).
Expr rebuild(ExprBuilder &b, const Expr &e,
             const std::function<Expr(const Expr &)> &leaf) {
  if (Expr r = leaf(e))
    return r;
  auto op = [&](unsigned i) { return rebuild(b, e.operand(i), leaf); };
  auto fold = [&](Expr (ExprBuilder::*f)(Expr, Expr)) {
    Expr acc = op(0);
    for (unsigned i = 1; i < e.numOperands(); ++i)
      acc = (b.*f)(acc, op(i));
    return acc;
  };
  switch (e.kind()) {
  case Kind::Constant: return b.constant(e.constant());
  case Kind::Variable: return b.variable(e.variable());
  case Kind::Add: return fold(&ExprBuilder::add);
  case Kind::Mul: return fold(&ExprBuilder::mul);
  case Kind::And: return fold(&ExprBuilder::bitAnd);
  case Kind::Or: return fold(&ExprBuilder::bitOr);
  case Kind::Xor: return fold(&ExprBuilder::bitXor);
  case Kind::Not: return b.bitNot(op(0));
  case Kind::Pow: return b.pow(op(0), e.operand(1).constant().getZExtValue());
  case Kind::LShr: return b.lshr(op(0), op(1));
  case Kind::UDiv: return b.udiv(op(0), op(1));
  case Kind::URem: return b.urem(op(0), op(1));
  }
  return Expr();
}
} // namespace

// Subterms that are no MBA operation (shifts right, division, remainder)
// become fresh variables for the simplifiers and are put back into the
// result: `(x >> 3) + y - ((x >> 3) & y)` simplifies to `(x >> 3) | y`.
// (Passed on as they are, the general route rewrote them into bit-index
// notation its own parser rejects.)
static Result simplifyOnce(const Expr &e, const Options &options) {
  if (!e || e.bitWidth() == 0 || e.bitWidth() > 64)
    return simplifyRoute(e, options);
  ExprBuilder b(e.bitWidth());
  unsigned first = variableBound(e), next = first;
  // Keyed by the subterm's printed form, as tokens.
  std::unordered_map<LSiMBA::MBA::Tokens, unsigned, LSiMBA::MBA::TextHash,
                     LSiMBA::MBA::TextEqual>
      index;
  std::vector<Expr> opaque;
  Expr abstracted = rebuild(b, e, [&](const Expr &x) -> Expr {
    if (x.kind() != Kind::LShr && x.kind() != Kind::UDiv &&
        x.kind() != Kind::URem)
      return Expr();
    LSiMBA::MBA::Tokens key;
    LSiMBA::MBA::treeTokens(*x.raw(), key);
    auto [it, fresh] = index.try_emplace(std::move(key), next);
    if (fresh) {
      opaque.push_back(x);
      ++next;
    }
    return b.variable(it->second);
  });
  if (opaque.empty() || !abstracted)
    return simplifyRoute(e, options);
  Result r = simplifyRoute(abstracted, options);
  if (r.status != Status::Simplified || !r.expr)
    return r;
  r.expr = rebuild(b, r.expr, [&](const Expr &x) -> Expr {
    if (x.kind() == Kind::Variable && x.variable() >= first &&
        x.variable() - first < opaque.size())
      return opaque[x.variable() - first];
    return Expr();
  });
  return r;
}

namespace {
// Options::cache: results by width, the options that change them and the
// expression's tokens.
struct CacheKey {
  unsigned width;
  unsigned flags;
  LSiMBA::MBA::Tokens expr;
  bool operator==(const CacheKey &o) const {
    return width == o.width && flags == o.flags &&
           LSiMBA::MBA::sameText(expr, o.expr);
  }
};
struct CacheKeyHash {
  size_t operator()(const CacheKey &k) const {
    return LSiMBA::MBA::hashText(k.expr) ^ (size_t(k.width) * 0x9e3779b97f4a7c15ull) ^
           (size_t(k.flags) << 7);
  }
};
std::mutex &cacheMutex() {
  static std::mutex m;
  return m;
}
std::unordered_map<CacheKey, Result, CacheKeyHash> &resultCache() {
  static std::unordered_map<CacheKey, Result, CacheKeyHash> c;
  return c;
}

bool isExact(const Result &r) {
  return r.guarantee == Guarantee::Construction ||
         r.guarantee == Guarantee::Proven;
}
} // namespace

void clearResultCache() {
  std::lock_guard<std::mutex> g(cacheMutex());
  resultCache().clear();
}

Result simplify(const Expr &e, const Options &options) {
  if (!options.exact && !options.narrowRoute && !options.cache)
    return simplifyOnce(e, options);

  CacheKey key;
  bool useCache = options.cache && e;
  if (useCache) {
    key.width = e.bitWidth();
    key.flags = unsigned(options.route) | unsigned(options.prove) << 4 |
                unsigned(options.exact) << 5 | unsigned(options.narrowRoute) << 6;
    LSiMBA::MBA::treeTokens(*e.raw(), key.expr);
    std::lock_guard<std::mutex> g(cacheMutex());
    auto it = resultCache().find(key);
    if (it != resultCache().end()) {
      Result r = it->second;
      r.cached = true;
      return r;
    }
  }

  using Clock = std::chrono::steady_clock;
  auto ms = [](Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
  };
  Options once = options;
  once.exact = once.narrowRoute = once.cache = false;

  auto t0 = Clock::now();
  Result r = simplifyOnce(e, once);
  auto t1 = Clock::now();
  Result::Times times;
  times.simplify = ms(t0, t1);

  if (options.exact && r.status == Status::Simplified &&
      r.guarantee == Guarantee::Sampled) {
    if (auto same = decideLinearEquivalence(e, r.expr)) {
      if (*same) {
        r.guarantee = Guarantee::Proven;
      } else {
        r.status = Status::Invalid;
        r.guarantee = Guarantee::None;
      }
    } else {
      Options prove = once;
      prove.prove = true;
      r = simplifyOnce(e, prove);
    }
    times.prove = ms(t1, Clock::now());
  }

  if (options.narrowRoute && e && r.status != Status::Simplified &&
      e.bitWidth() > 16) {
    auto t2 = Clock::now();
    ExprBuilder narrow(16);
    Options at16 = once;
    at16.prove = false; // the candidate is proven at the full width
    Result r16 = simplifyOnce(narrow.import(e), at16);
    if (r16.status == Status::Simplified) {
      ExprBuilder wide(e.bitWidth());
      Expr candidate = wide.import(r16.expr);
      if (proveEquivalent(e, candidate)) {
        r.status = Status::Simplified;
        r.guarantee = Guarantee::Proven;
        r.expr = candidate;
      }
    }
    times.narrow = ms(t2, Clock::now());
  }

  if (options.exact && r.status == Status::Simplified && !isExact(r)) {
    r.status = Status::Invalid;
    r.guarantee = Guarantee::None;
  }
  r.times = times;

  if (useCache) {
    std::lock_guard<std::mutex> g(cacheMutex());
    if (resultCache().size() > 200000)
      resultCache().clear();
    resultCache().emplace(std::move(key), r);
  }
  return r;
}

namespace {
/// `e` as a Z3 bit-vector term (tree-native; no string round trip).
z3::expr toZ3(z3::context &ctx, const Expr &e,
              std::map<unsigned, z3::expr> &vars) {
  unsigned w = e.bitWidth();
  auto op = [&](unsigned i) { return toZ3(ctx, e.operand(i), vars); };
  auto fold = [&](auto f) {
    z3::expr acc = op(0);
    for (unsigned i = 1; i < e.numOperands(); ++i)
      acc = f(acc, op(i));
    return acc;
  };
  switch (e.kind()) {
  case Kind::Constant:
    return ctx.bv_val(
        std::to_string(e.constant().zextOrTrunc(w).getZExtValue()).c_str(), w);
  case Kind::Variable: {
    auto it = vars.find(e.variable());
    if (it == vars.end())
      it = vars
               .emplace(e.variable(),
                        ctx.bv_const(("x" + std::to_string(e.variable())).c_str(),
                                     w))
               .first;
    return it->second;
  }
  case Kind::Add: return fold([](z3::expr a, z3::expr b) { return a + b; });
  case Kind::Mul: return fold([](z3::expr a, z3::expr b) { return a * b; });
  case Kind::And: return fold([](z3::expr a, z3::expr b) { return a & b; });
  case Kind::Or: return fold([](z3::expr a, z3::expr b) { return a | b; });
  case Kind::Xor: return fold([](z3::expr a, z3::expr b) { return a ^ b; });
  case Kind::Not: return ~op(0);
  case Kind::LShr: return z3::lshr(op(0), op(1));
  case Kind::UDiv: return z3::udiv(op(0), op(1));
  case Kind::URem: return z3::urem(op(0), op(1));
  case Kind::Pow: {
    uint64_t k = e.operand(1).constant().getZExtValue();
    z3::expr base = op(0), acc = ctx.bv_val(1, w);
    for (uint64_t i = 0; i < k && i < 64; ++i)
      acc = acc * base;
    return acc;
  }
  }
  return ctx.bv_val(0, w);
}
} // namespace

namespace {
/// Polynomial over "atoms" (conjunctions of variables, as variable bit
/// masks) with coefficients mod 2^w; a monomial is a sorted multiset of
/// atoms, the empty monomial is the constant term.
using Monomial = std::vector<uint32_t>;
using Poly = std::map<Monomial, llvm::APInt>;

struct Algebra {
  unsigned w;
  size_t maxTerms = 20000;
  bool failed = false;

  void addTerm(Poly &p, const Monomial &m, const llvm::APInt &c) {
    if (c.isZero())
      return;
    auto [it, inserted] = p.try_emplace(m, c);
    if (!inserted) {
      it->second += c;
      if (it->second.isZero())
        p.erase(it);
    }
    if (p.size() > maxTerms)
      failed = true;
  }
  Poly constant(const llvm::APInt &c) {
    Poly p;
    addTerm(p, {}, c);
    return p;
  }
  Poly add(const Poly &a, const Poly &b) {
    Poly r = a;
    for (auto &[m, c] : b)
      addTerm(r, m, c);
    return r;
  }
  Poly mul(const Poly &a, const Poly &b) {
    Poly r;
    for (auto &[ma, ca] : a)
      for (auto &[mb, cb] : b) {
        if (failed)
          return r;
        Monomial m = ma;
        m.insert(m.end(), mb.begin(), mb.end());
        std::sort(m.begin(), m.end());
        addTerm(r, m, ca * cb);
      }
    return r;
  }

  /// Variables of a purely bitwise tree (constants only 0 and -1), or
  /// false if it is not one.
  bool bitwiseVars(const Expr &e, std::vector<unsigned> &vars) {
    switch (e.kind()) {
    case Kind::Variable:
      if (!llvm::is_contained(vars, e.variable()))
        vars.push_back(e.variable());
      return true;
    case Kind::Constant:
      return e.constant().isZero() || e.constant().isAllOnes();
    case Kind::Not:
    case Kind::And:
    case Kind::Or:
    case Kind::Xor:
      for (unsigned i = 0; i < e.numOperands(); ++i)
        if (!bitwiseVars(e.operand(i), vars))
          return false;
      return true;
    default:
      return false;
    }
  }
  /// One bit of a purely bitwise tree under a 0/1 assignment.
  bool evalBit(const Expr &e, const std::vector<unsigned> &vars,
               uint32_t assign) {
    switch (e.kind()) {
    case Kind::Variable: {
      auto pos = llvm::find(vars, e.variable()) - vars.begin();
      return (assign >> pos) & 1;
    }
    case Kind::Constant:
      return e.constant().isAllOnes();
    case Kind::Not:
      return !evalBit(e.operand(0), vars, assign);
    case Kind::And: {
      bool r = true;
      for (unsigned i = 0; i < e.numOperands(); ++i)
        r = r && evalBit(e.operand(i), vars, assign);
      return r;
    }
    case Kind::Or: {
      bool r = false;
      for (unsigned i = 0; i < e.numOperands(); ++i)
        r = r || evalBit(e.operand(i), vars, assign);
      return r;
    }
    case Kind::Xor: {
      bool r = false;
      for (unsigned i = 0; i < e.numOperands(); ++i)
        r = r != evalBit(e.operand(i), vars, assign);
      return r;
    }
    default:
      return false;
    }
  }

  /// A bitwise tree as a linear combination of conjunctions (Moebius
  /// inversion of its truth table); the empty conjunction is all ones, -1.
  Poly linearize(const Expr &e, const std::vector<unsigned> &vars) {
    unsigned k = vars.size();
    std::vector<int64_t> coef(size_t(1) << k);
    for (uint32_t s = 0; s < (1u << k); ++s) {
      int64_t c = 0;
      for (uint32_t t = s;; t = (t - 1) & s) {
        int sign = (__builtin_popcount(s ^ t) & 1) ? -1 : 1;
        c += sign * int64_t(evalBit(e, vars, t));
        if (!t)
          break;
      }
      coef[s] = c;
    }
    Poly p;
    for (uint32_t s = 0; s < (1u << k); ++s) {
      if (!coef[s])
        continue;
      llvm::APInt c(w, uint64_t(coef[s]), /*isSigned=*/true);
      if (!s) {
        addTerm(p, {}, -c); // the all-ones conjunction is -1
        continue;
      }
      uint32_t mask = 0;
      for (unsigned i = 0; i < k; ++i)
        if ((s >> i) & 1)
          mask |= 1u << vars[i];
      addTerm(p, {mask}, c);
    }
    return p;
  }

  Poly canonical(const Expr &e) {
    if (failed)
      return {};
    switch (e.kind()) {
    case Kind::Constant:
      return constant(e.constant().zextOrTrunc(w));
    case Kind::Variable:
      if (e.variable() >= 32) {
        failed = true;
        return {};
      }
      return Poly{{Monomial{1u << e.variable()}, llvm::APInt(w, 1)}};
    case Kind::Add: {
      Poly r;
      for (unsigned i = 0; i < e.numOperands(); ++i)
        r = add(r, canonical(e.operand(i)));
      return r;
    }
    case Kind::Mul: {
      Poly r = constant(llvm::APInt(w, 1));
      for (unsigned i = 0; i < e.numOperands(); ++i)
        r = mul(r, canonical(e.operand(i)));
      return r;
    }
    case Kind::Pow: {
      uint64_t k = e.operand(1).constant().getZExtValue();
      if (k > 16) {
        failed = true;
        return {};
      }
      Poly base = canonical(e.operand(0)), r = constant(llvm::APInt(w, 1));
      for (uint64_t i = 0; i < k; ++i)
        r = mul(r, base);
      return r;
    }
    case Kind::Not:
    case Kind::And:
    case Kind::Or:
    case Kind::Xor: {
      std::vector<unsigned> vars;
      if (!bitwiseVars(e, vars) || vars.size() > 12) {
        failed = true;
        return {};
      }
      return linearize(e, vars);
    }
    default:
      failed = true;
      return {};
    }
  }
};
} // namespace

namespace {
// Exact equivalence of linear MBAs whose bitwise parts may contain
// constants (see decideLinearEquivalence in Core.h). Bit i of a bitwise
// term depends only on bit i of its variables and constants, so at width w
//   e(x) = sum_i 2^i * g_i(x_i)  (mod 2^w),
// x_i the variables' bits at position i, g_i the linear combination of the
// terms' bits there. With d_i = g_i(a) - g_i(b) and the x_i independent:
//   a == b  <=>  d_i(v) - d_i(0) == 0 (mod 2^(w-i)) for all i and v,
//                and sum_i 2^i * d_i(0) == 0 (mod 2^w).
// Shifts, division, remainder and powers are opaque variables (the same
// subterm on both sides is the same variable): sound for "equal", not
// complete, so with them a difference is "undecided".
struct LinearAtoms {
  std::map<const void *, unsigned> index;
  std::map<std::string, unsigned> byText;
  unsigned next = 0;
};

bool isAtomKind(Kind k) {
  return k == Kind::LShr || k == Kind::UDiv || k == Kind::URem || k == Kind::Pow;
}

void collectAtoms(const Expr &e, LinearAtoms &atoms) {
  if (isAtomKind(e.kind())) {
    const void *key = e.raw().get();
    if (atoms.index.count(key))
      return;
    auto it = atoms.byText.try_emplace(e.str(), atoms.next).first;
    if (it->second == atoms.next)
      ++atoms.next;
    atoms.index[key] = it->second;
    return;
  }
  for (unsigned i = 0; i < e.numOperands(); ++i)
    collectAtoms(e.operand(i), atoms);
}

bool isBitwiseTerm(const Expr &e) {
  switch (e.kind()) {
  case Kind::Constant:
  case Kind::Variable:
    return true;
  case Kind::Not:
  case Kind::And:
  case Kind::Or:
  case Kind::Xor:
    for (unsigned i = 0; i < e.numOperands(); ++i)
      if (!isBitwiseTerm(e.operand(i)))
        return false;
    return true;
  default:
    return isAtomKind(e.kind());
  }
}

bool isLinearTerm(const Expr &e) {
  if (isBitwiseTerm(e))
    return true;
  if (e.kind() == Kind::Add) {
    for (unsigned i = 0; i < e.numOperands(); ++i)
      if (!isLinearTerm(e.operand(i)))
        return false;
    return true;
  }
  if (e.kind() == Kind::Mul) {
    unsigned nonConst = 0;
    for (unsigned i = 0; i < e.numOperands(); ++i) {
      const Expr o = e.operand(i);
      if (o.kind() == Kind::Constant)
        continue;
      if (++nonConst > 1 || !isLinearTerm(o))
        return false;
    }
    return true;
  }
  return false;
}

void maxVariable(const Expr &e, int &maxVar) {
  if (isAtomKind(e.kind()))
    return;
  if (e.kind() == Kind::Variable) {
    maxVar = std::max(maxVar, int(e.variable()));
    return;
  }
  for (unsigned i = 0; i < e.numOperands(); ++i)
    maxVariable(e.operand(i), maxVar);
}

/// Bit `pos` of a bitwise term; bit k of `v` is variable (or atom) k.
unsigned bitAt(const Expr &e, unsigned pos, uint64_t v, const LinearAtoms &atoms) {
  if (isAtomKind(e.kind()))
    return (v >> atoms.index.at(e.raw().get())) & 1;
  switch (e.kind()) {
  case Kind::Constant:
    return pos < e.constant().getBitWidth() && e.constant()[pos];
  case Kind::Variable:
    return (v >> e.variable()) & 1;
  case Kind::Not:
    return 1 - bitAt(e.operand(0), pos, v, atoms);
  case Kind::And: {
    unsigned r = 1;
    for (unsigned i = 0; i < e.numOperands() && r; ++i)
      r &= bitAt(e.operand(i), pos, v, atoms);
    return r;
  }
  case Kind::Or: {
    unsigned r = 0;
    for (unsigned i = 0; i < e.numOperands() && !r; ++i)
      r |= bitAt(e.operand(i), pos, v, atoms);
    return r;
  }
  case Kind::Xor: {
    unsigned r = 0;
    for (unsigned i = 0; i < e.numOperands(); ++i)
      r ^= bitAt(e.operand(i), pos, v, atoms);
    return r;
  }
  default:
    return 0; // not reached: isLinearTerm is checked first
  }
}

/// g_pos(v) of a linear term, mod 2^64 (the caller reduces mod 2^w).
uint64_t columnValue(const Expr &e, unsigned pos, uint64_t v, const LinearAtoms &atoms) {
  if (isBitwiseTerm(e))
    return bitAt(e, pos, v, atoms);
  if (e.kind() == Kind::Add) {
    uint64_t sum = 0;
    for (unsigned i = 0; i < e.numOperands(); ++i)
      sum += columnValue(e.operand(i), pos, v, atoms);
    return sum;
  }
  // Mul: the constants times the one linear operand; constants only are a
  // constant (its bit at this position).
  uint64_t factor = 1, inner = 0;
  bool hasInner = false;
  for (unsigned i = 0; i < e.numOperands(); ++i) {
    const Expr o = e.operand(i);
    if (o.kind() == Kind::Constant) {
      factor *= o.constant().zextOrTrunc(64).getZExtValue();
    } else {
      inner = columnValue(o, pos, v, atoms);
      hasInner = true;
    }
  }
  return hasInner ? factor * inner : (pos < 64 ? (factor >> pos) & 1 : 0);
}
} // namespace

std::optional<bool> decideLinearEquivalence(const Expr &a, const Expr &b,
                                            unsigned maxVars) {
  if (!a || !b || a.bitWidth() != b.bitWidth() || a.bitWidth() > 64)
    return std::nullopt;
  if (!isLinearTerm(a) || !isLinearTerm(b))
    return std::nullopt;
  int maxVar = -1;
  maxVariable(a, maxVar);
  maxVariable(b, maxVar);
  LinearAtoms atoms;
  atoms.next = unsigned(maxVar + 1);
  collectAtoms(a, atoms);
  collectAtoms(b, atoms);
  const bool opaque = !atoms.byText.empty();
  const unsigned t = atoms.next, w = a.bitWidth();
  if (t > maxVars || t >= 64)
    return std::nullopt;
  auto modPow2 = [](uint64_t x, unsigned bits) {
    return bits >= 64 ? x : x & ((uint64_t(1) << bits) - 1);
  };
  auto different = [&]() -> std::optional<bool> {
    if (opaque)
      return std::nullopt;
    return false;
  };
  uint64_t total = 0;
  for (unsigned i = 0; i < w; ++i) {
    const uint64_t d0 = columnValue(a, i, 0, atoms) - columnValue(b, i, 0, atoms);
    total += d0 << i;
    for (uint64_t v = 1; v < (uint64_t(1) << t); ++v) {
      const uint64_t d = columnValue(a, i, v, atoms) - columnValue(b, i, v, atoms);
      if (modPow2(d - d0, w - i) != 0)
        return different();
    }
  }
  if (modPow2(total, w) != 0)
    return different();
  return true;
}

bool proveEquivalent(const Expr &a, const Expr &b, unsigned timeoutMs) {
  if (!a || !b || a.bitWidth() != b.bitWidth() || a.bitWidth() > 64)
    return false;
  // Exact algebra first: both sides as polynomials over conjunctions of
  // variables. Equal polynomials mean equal functions (the converse need
  // not hold, so a difference falls through to Z3).
  {
    Algebra alg{a.bitWidth()};
    Poly pa = alg.canonical(a), pb = alg.canonical(b);
    if (!alg.failed && pa == pb)
      return true;
  }
  // Linear MBAs with constants inside the bitwise parts: decided exactly
  // without a solver (Z3 can take minutes on these: bit-blasting does not
  // see that each bit position is independent).
  if (std::optional<bool> linear = decideLinearEquivalence(a, b))
    return *linear;
  try {
    z3::context ctx;
    std::map<unsigned, z3::expr> vars;
    z3::expr ea = toZ3(ctx, a, vars), eb = toZ3(ctx, b, vars);
    z3::solver solver(ctx, "QF_BV");
    z3::params p(ctx);
    if (timeoutMs)
      p.set("timeout", timeoutMs);
    solver.set(p);
    solver.add(ea != eb);
    return solver.check() == z3::unsat;
  } catch (const z3::exception &) {
    return false;
  }
}

} // namespace simba
