// Checks the simba/Core.h API: builds MBAs, simplifies them and compares
// the result with the input on random values (an evaluator independent of
// SiMBA's own checks).
#include "simba/Core.h"

#include <cstdio>
#include <optional>
#include <functional>
#include <random>
#include <vector>

using simba::Expr;
using simba::Kind;
using llvm::APInt;

static APInt eval(const Expr &e, const std::vector<APInt> &vars) {
  unsigned w = e.bitWidth();
  auto op = [&](unsigned i) { return eval(e.operand(i), vars); };
  switch (e.kind()) {
  case Kind::Constant: return e.constant();
  case Kind::Variable: return vars.at(e.variable());
  case Kind::Add: {
    APInt r(w, 0);
    for (unsigned i = 0; i < e.numOperands(); ++i)
      r += op(i);
    return r;
  }
  case Kind::Mul: {
    APInt r(w, 1);
    for (unsigned i = 0; i < e.numOperands(); ++i)
      r *= op(i);
    return r;
  }
  case Kind::Pow: {
    APInt base = op(0), r(w, 1);
    for (uint64_t k = op(1).getZExtValue(); k; --k)
      r *= base;
    return r;
  }
  case Kind::Not: return ~op(0);
  case Kind::And: {
    APInt r = op(0);
    for (unsigned i = 1; i < e.numOperands(); ++i)
      r &= op(i);
    return r;
  }
  case Kind::Or: {
    APInt r = op(0);
    for (unsigned i = 1; i < e.numOperands(); ++i)
      r |= op(i);
    return r;
  }
  case Kind::Xor: {
    APInt r = op(0);
    for (unsigned i = 1; i < e.numOperands(); ++i)
      r ^= op(i);
    return r;
  }
  case Kind::LShr: return op(0).lshr(op(1).getLimitedValue(w));
  case Kind::UDiv: { APInt d = op(1); return d.isZero() ? APInt(w, 0) : op(0).udiv(d); }
  case Kind::URem: { APInt d = op(1); return d.isZero() ? op(0) : op(0).urem(d); }
  }
  return APInt(w, 0);
}

static bool sameOnRandomInputs(const Expr &a, const Expr &b, unsigned vars) {
  std::mt19937_64 rng(42);
  for (int t = 0; t < 2000; ++t) {
    std::vector<APInt> v;
    for (unsigned i = 0; i < vars; ++i)
      v.push_back(APInt(a.bitWidth(), rng(), /*isSigned=*/false,
                        /*implicitTrunc=*/true));
    if (eval(a, v) != eval(b, v))
      return false;
  }
  return true;
}

static int failures = 0;

static void check(const char *name, const Expr &in, unsigned vars,
                  simba::Guarantee minimum) {
  simba::Result r = simba::simplify(in);
  bool ok = r.status == simba::Status::Simplified && r.expr &&
            sameOnRandomInputs(in, r.expr, vars) &&
            int(r.guarantee) >= int(minimum);
  std::printf("%s %s: %s -> %s (status %d, guarantee %d)\n",
              ok ? "PASS" : "FAIL", name, in.str().c_str(),
              r.expr ? r.expr.str().c_str() : "-", int(r.status),
              int(r.guarantee));
  failures += !ok;
}

int main() {
  simba::ExprBuilder b(64);
  Expr x = b.variable(0), y = b.variable(1), z = b.variable(2);

  // Linear: (x ^ y) + 2 * (x & y) == x + y.
  check("linear", b.add(b.bitXor(x, y), b.mul(b.constant(2), b.bitAnd(x, y))),
        2, simba::Guarantee::Construction);

  // A shifted input is an opaque term: (x >> 3) + y - ((x >> 3) & y) ==
  // (x >> 3) | y.
  check("opaque-shift",
        b.sub(b.add(b.lshr(x, b.constant(3)), y),
              b.bitAnd(b.lshr(x, b.constant(3)), y)),
        2, simba::Guarantee::Construction);

  // Linear with a constant and three variables:
  // (x | y) - (x & y) + 3 * (z & ~z) + 7 == (x ^ y) + 7.
  check("linear3",
        b.add(b.sub(b.bitOr(x, y), b.bitAnd(x, y)),
              b.add(b.mul(b.constant(3), b.bitAnd(z, b.bitNot(z))),
                    b.constant(7))),
        3, simba::Guarantee::Construction);

  // Nonlinear: (x & y) * (x | y) + (x & ~y) * (~x & y) == x * y. SiMBA's
  // general route runs up to 16 bits (at 64 bits it is reported as not
  // simplified).
  simba::ExprBuilder b16(16);
  Expr p = b16.variable(0), q = b16.variable(1);
  check("product16",
        b16.add(b16.mul(b16.bitAnd(p, q), b16.bitOr(p, q)),
                b16.mul(b16.bitAnd(p, b16.bitNot(q)),
                        b16.bitAnd(b16.bitNot(p), q))),
        2, simba::Guarantee::Sampled);

  // 32-bit: (x + y) - 2 * (x & y) == x ^ y.
  simba::ExprBuilder b32(32);
  Expr a = b32.variable(0), c = b32.variable(1);
  check("linear32",
        b32.sub(b32.add(a, c), b32.mul(b32.constant(2), b32.bitAnd(a, c))), 2,
        simba::Guarantee::Construction);

  // Nonlinear at 64 bits: simplify at 16, import the result back, prove it.
  {
    Expr in64 = b.add(b.mul(b.bitAnd(x, y), b.bitOr(x, y)),
                      b.mul(b.bitAnd(x, b.bitNot(y)), b.bitAnd(b.bitNot(x), y)));
    simba::Result r16 = simba::simplify(b16.import(in64));
    Expr back = r16.expr ? b.import(r16.expr) : Expr();
    bool ok = back && simba::proveEquivalent(in64, back) &&
              sameOnRandomInputs(in64, back, 2);
    std::printf("%s import+prove: %s -> %s\n", ok ? "PASS" : "FAIL",
                in64.str().c_str(), back ? back.str().c_str() : "-");
    failures += !ok;
    bool neq = !simba::proveEquivalent(b.add(x, y), b.sub(x, y)) &&
               // One product term missing: the algebra sees a difference
               // and Z3 cannot prove it either.
               !simba::proveEquivalent(b.mul(b.bitAnd(x, y), b.bitOr(x, y)),
                                       b.mul(x, y), 1000);
    std::printf("%s prove rejects x+y == x-y\n", neq ? "PASS" : "FAIL");
    failures += !neq;
  }

  // Linear MBAs with constants inside the bitwise parts: decided without a
  // solver (Z3 alone ran into its timeout on the first pair).
  for (unsigned w : {32u, 64u}) {
    simba::ExprBuilder lb(w);
    Expr x0 = lb.variable(0), x1 = lb.variable(1), x2 = lb.variable(2),
         x3 = lb.variable(3);
    Expr K = lb.constant(305421169), two = lb.constant(2), four = lb.constant(4);
    Expr t = lb.bitXor(lb.bitXor(lb.bitXor(lb.bitXor(x0, x1), lb.bitNot(x1)), x2), x3);
    Expr lhs = lb.sub(lb.mul(two, lb.bitOr(lb.bitNot(t), K)),
                      lb.bitXor(t, lb.constant(llvm::APInt(w, -305421170, true))));
    Expr rhs = K;
    rhs = lb.sub(rhs, lb.mul(two, lb.bitAnd(x0, x2)));
    rhs = lb.sub(rhs, lb.mul(two, lb.bitAnd(x0, x3)));
    rhs = lb.sub(rhs, lb.mul(two, lb.bitAnd(x2, x3)));
    rhs = lb.add(rhs, lb.mul(four, lb.bitAnd(lb.bitAnd(x0, x2), x3)));
    rhs = lb.add(lb.add(lb.add(rhs, x0), x2), x3);
    // One bit of the constant changed.
    Expr off = lb.add(lb.bitXor(lb.bitXor(x0, x2), x3), lb.constant(305421168));
    // 2^(w-1) * (x & 3) == 2^(w-1) * (x & 1); 2^(w-2) * ... is not.
    llvm::APInt top = llvm::APInt::getOneBitSet(w, w - 1), half = llvm::APInt::getOneBitSet(w, w - 2);
    Expr m3 = lb.bitAnd(x0, lb.constant(3)), m1 = lb.bitAnd(x0, lb.constant(1));
    // The same shift on both sides is one opaque term; different shifts of
    // one value are not independent: undecided, never "different".
    Expr s3 = lb.lshr(x0, lb.constant(3)), s4 = lb.lshr(x0, lb.constant(4));
    bool ok = simba::proveEquivalent(lhs, rhs, 1000) &&
              simba::decideLinearEquivalence(lhs, rhs) == std::optional<bool>(true) &&
              simba::decideLinearEquivalence(lhs, off) == std::optional<bool>(false) &&
              simba::decideLinearEquivalence(lb.mul(m3, lb.constant(top)), lb.mul(m1, lb.constant(top))) == std::optional<bool>(true) &&
              simba::decideLinearEquivalence(lb.mul(m3, lb.constant(half)), lb.mul(m1, lb.constant(half))) == std::optional<bool>(false) &&
              simba::decideLinearEquivalence(lb.add(s3, x1), lb.add(x1, s3)) == std::optional<bool>(true) &&
              !simba::decideLinearEquivalence(s3, s4).has_value() &&
              !simba::decideLinearEquivalence(lb.mul(x0, x1), lb.mul(x1, x0)).has_value();
    std::printf("%s linear MBAs with constants, %u bits\n", ok ? "PASS" : "FAIL", w);
    failures += !ok;
  }

  // Wider than the core handles.
  simba::ExprBuilder b128(128);
  simba::Result wide = simba::simplify(b128.add(b128.variable(0), b128.variable(1)));
  bool wideOk = wide.status == simba::Status::Unsupported;
  std::printf("%s unsupported width\n", wideOk ? "PASS" : "FAIL");
  failures += !wideOk;

  std::printf("%d failures\n", failures);
  return failures != 0;
}
