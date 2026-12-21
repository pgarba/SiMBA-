// simba::simplify with Options::exact, narrowRoute and cache against the same
// steps written out by a caller (as Kraftwerk's MBA pass did before they
// moved into SiMBA): equal status, guarantee and result. Also: with exact a
// Simplified result is Construction or Proven; the cache returns the stored
// result, keys on the options and forgets on clearResultCache().
#include "simba/Core.h"
#include "MBA/Parser.h"
#include "MBA/TreeText.h"

#include <cstdio>

using namespace simba;

static int failures = 0, checked = 0;

static void fail(const char *what, unsigned w, const char *text) {
  printf("FAIL %s: [%u] %s\n", what, w, text);
  ++failures;
}

// The steps as a caller wrote them out.
static Result byHand(const Expr &e, bool exact, bool narrowRoute) {
  Result r = simplify(e);
  if (r.status == Status::Simplified && r.guarantee == Guarantee::Sampled &&
      exact) {
    if (auto same = decideLinearEquivalence(e, r.expr)) {
      if (*same) {
        r.guarantee = Guarantee::Proven;
      } else {
        r.status = Status::Invalid;
        r.guarantee = Guarantee::None;
      }
    } else {
      Options prove;
      prove.prove = true;
      r = simplify(e, prove);
    }
  }
  if (narrowRoute && r.status != Status::Simplified && e.bitWidth() > 16) {
    ExprBuilder narrow(16), wide(e.bitWidth());
    Result r16 = simplify(narrow.import(e));
    if (r16.status == Status::Simplified) {
      Expr candidate = wide.import(r16.expr);
      if (proveEquivalent(e, candidate)) {
        r.status = Status::Simplified;
        r.guarantee = Guarantee::Proven;
        r.expr = candidate;
      }
    }
  }
  return r;
}

static bool exactGuarantee(const Result &r) {
  return r.guarantee == Guarantee::Construction ||
         r.guarantee == Guarantee::Proven;
}

static bool sameResult(const Result &a, const Result &b) {
  return a.status == b.status && a.guarantee == b.guarantee &&
         LSiMBA::MBA::sameTree(a.expr.raw().get(), b.expr.raw().get());
}

static const struct {
  unsigned width;
  const char *text;
} kCases[] = {
    {64, "(x0^x1)+2*(x0&x1)"},
    {64, "3*(x0&~x1)-(~x0|x1)+7"},
    {64, "(x0|5)-(x0&5)+(x0^5)"},
    {64, "(x0&x1)*(x0|x1)+(x0&~x1)*(~x0&x1)"},
    {32, "(x0&x1)*(x0|x1)+(x0&~x1)*(~x0&x1)"},
    {64, "(x0+x1)*(x0+x1)-x0*x0-2*x0*x1"},
    {16, "(x0&x1)*(x0|x1)+(x0&~x1)*(~x0&x1)"},
    {8, "(x0^x1)*(x0&x1)+(x0|x1)*(x0|x1)"},
    {64, "((x0>>3)+x1)-((x0>>3)&x1)"},
    {64, "x0*x1+x2"},
    {32, "x0*x0*x1+(x1&x2)"},
    {8, "x0+x1"},
};

int main() {
  for (auto &c : kCases) {
    auto n = LSiMBA::MBA::parse(c.text, c.width);
    if (!n) {
      fail("parse", c.width, c.text);
      continue;
    }
    Expr e = Expr::fromRaw(n);
    for (int exact = 0; exact < 2; ++exact)
      for (int narrow = 0; narrow < 2; ++narrow) {
        ++checked;
        Result want = byHand(e, exact, narrow);
        if (exact && want.status == Status::Simplified && !exactGuarantee(want)) {
          want.status = Status::Invalid;
          want.guarantee = Guarantee::None;
        }
        Options o;
        o.exact = exact;
        o.narrowRoute = narrow;
        Result got = simplify(e, o);
        if (!sameResult(got, want) || got.cached)
          fail(exact ? (narrow ? "exact+narrow" : "exact") : (narrow ? "narrow" : "plain"),
               c.width, c.text);
        if (exact && got.status == Status::Simplified && !exactGuarantee(got))
          fail("exact result not exact", c.width, c.text);
        if (got.times.simplify < 0 || got.times.prove < 0 || got.times.narrow < 0)
          fail("times", c.width, c.text);

        // The cache: first call computes, the second returns it.
        o.cache = true;
        Result first = simplify(e, o);
        Result second = simplify(e, o);
        if (!sameResult(first, want) || !sameResult(second, want) || !second.cached)
          fail("cache", c.width, c.text);
      }
  }

  // Options are part of the key; clearResultCache forgets.
  clearResultCache();
  Expr e = Expr::fromRaw(LSiMBA::MBA::parse("(x0^x1)+2*(x0&x1)", 64));
  Options a, b;
  a.cache = b.cache = true;
  b.exact = true;
  ++checked;
  if (simplify(e, a).cached || simplify(e, b).cached || !simplify(e, a).cached)
    fail("cache keys", 64, "options");
  // The same text built separately hits the same entry.
  Expr again = Expr::fromRaw(LSiMBA::MBA::parse("(x0^x1)+2*(x0&x1)", 64));
  if (!simplify(again, a).cached)
    fail("cache keys", 64, "same text");
  Expr narrower = Expr::fromRaw(LSiMBA::MBA::parse("(x0^x1)+2*(x0&x1)", 32));
  if (simplify(narrower, a).cached)
    fail("cache keys", 32, "width");
  clearResultCache();
  if (simplify(e, a).cached)
    fail("clearResultCache", 64, "");

  printf("%d checked, %d failures\n", checked, failures);
  return failures != 0;
}
