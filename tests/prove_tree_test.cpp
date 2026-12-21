// The Z3 provers on trees against the provers on the printed text: the
// term getZ3ExprFromTree builds is the term getZ3ExprFromString builds from
// toString() (the same Z3 AST), and proveEquivalent, isSemiLinearClass,
// proveSemiLinear and the legacy simplifier's Z3 check give the verdicts of
// the text versions. Runs with SIMBA_TEXT_CHECK, which also compares the
// readers' token streams. Covers names one of which is a prefix of another
// (the text reader splits "x1" into x and 1 when "x" is listed first), names
// the number normaliser rewrites, shifts, powers and wide constants.
// The legacy simplifier's text way misreads names one of which is a prefix
// of another (x1+x gives 1+11*x); its tree way reads them right, so for
// those only a tree result it accepts is checked (equivalent to the input).
#include "MBA/Parser.h"
#include "MBA/SemiLinearProver.h"
#include "MBA/TreeText.h"
#include "MBA/Verify.h"
#include "ShuttingYard.h"
#include "Simplifier.h"
#include "Z3Prover.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

using namespace LSiMBA::MBA;

struct Case {
  int width;
  const char *a, *b;
};

static const Case kCases[] = {
    {64, "x+y", "(x&y)+(x|y)"},
    {64, "x+y", "x|y"},
    {64, "(x^y)+2*(x&y)", "x+y"},
    {8, "(x^y)+2*(x&y)", "x+y"},
    {16, "3*(x&~y)-(~x|y)+7", "3*x-2*(x&y)+(x&~y)*0-~x-(x&y)+6"},
    {64, "x1+x", "2*x"},
    {64, "x+x1", "(x&x1)+(x|x1)"},
    {64, "x1*x+3", "x*x1+3"},
    {64, "x10+x1+x", "x+x1+x10"},
    {64, "a0x1+b", "(a0x1&b)+(a0x1|b)"},
    {64, "x0b1-y", "x0b1+~y+1"},
    {64, "(x+y)**2", "x*x+2*x*y+y*y"},
    {64, "((x+5)^12)>>4", "((5+x)^12)>>4"},
    {64, "x<<3", "8*x"},
    {32, "-(x&y)-~x", "~(x&y)+1+x+1"},
    {64, "18446744073709551615*x+y", "y-x"},
    {64, "~-x", "x-1"},
    {64, "-~x", "x+1"},
    {8, "200*x+100*x", "44*x"},
    {64, "x*y", "x&y"},
};

static int failures = 0;
static int checked = 0;

static void fail(const char *what, const Case &c) {
  printf("FAIL %s: [%d] %s | %s\n", what, c.width, c.a, c.b);
  ++failures;
}

static std::vector<std::string> varsOf(Node &a, Node &b) {
  std::vector<std::string> v;
  a.collectVariables(v);
  b.collectVariables(v);
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  return v;
}

static bool hasPrefixNames(const std::vector<std::string> &v) {
  for (auto &a : v)
    for (auto &b : v)
      if (a != b && b.compare(0, a.size(), a) == 0)
        return true;
  return false;
}

// The same Z3 AST from the tree and from its text, or both rejected.
static bool sameTerm(Node &n, int w, std::vector<std::string> vars) {
  z3::context c;
  std::map<std::string, llvm::Type *> types;
  std::map<std::string, z3::expr *> m0, m1;
  std::vector<std::string> v0 = vars, v1 = vars;
  std::string text = n.toString();
  bool ok0 = true, ok1 = true;
  z3::expr e0 = c.bv_val(0, w), e1 = c.bv_val(0, w);
  try {
    e0 = getZ3ExprFromString(c, text, w, v0, types, m0);
  } catch (const z3::exception &) {
    ok0 = false;
  }
  try {
    e1 = getZ3ExprFromTree(c, n, w, v1, types, m1);
  } catch (const z3::exception &) {
    ok1 = false;
  }
  for (auto &p : m0)
    delete p.second;
  for (auto &p : m1)
    delete p.second;
  return ok0 == ok1 && (!ok0 || e0.id() == e1.id());
}

int main() {
  setenv("SIMBA_TEXT_CHECK", "1", 1);
  for (const Case &c : kCases) {
    auto a = parse(c.a, c.width);
    auto b = parse(c.b, c.width);
    if (!a || !b) {
      fail("parse", c);
      continue;
    }
    ++checked;
    std::vector<std::string> vars = varsOf(*a, *b);
    if (!sameTerm(*a, c.width, vars) || !sameTerm(*b, c.width, vars))
      fail("term", c);
    // Also with the list in the other order (the reader's prefix scan
    // follows it).
    std::vector<std::string> rev(vars.rbegin(), vars.rend());
    if (!sameTerm(*a, c.width, rev) || !sameTerm(*b, c.width, rev))
      fail("term (reversed names)", c);

    std::string ta = a->toString(), tb = b->toString();
    if (proveEquivalent(*a, *b, c.width) != proveEquivalent(ta, tb, c.width))
      fail("proveEquivalent", c);
    if (isSemiLinearClass(*a, c.width, vars) != isSemiLinearClass(ta, c.width, vars))
      fail("isSemiLinearClass", c);
    unsigned d0 = 0, d1 = 0;
    if (proveSemiLinear(*a, *b, c.width, vars, &d0) !=
            proveSemiLinear(ta, tb, c.width, vars, &d1) ||
        d0 != d1)
      fail("proveSemiLinear", c);
    std::vector<std::string> v0 = vars, v1 = vars;
    if (proveReplacement(*a, *b, c.width, v0) != proveReplacement(ta, tb, c.width, v1))
      fail("proveReplacement", c);

    // The legacy simplifier with its Z3 check, from the tree and the text.
    std::string out;
    bool okText = LSiMBA::Simplifier(c.width, false, ta).simplify(out, true, true);
    std::shared_ptr<Node> t;
    bool okTree = LSiMBA::Simplifier(c.width, false, a).simplify(t, true, true);
    auto back = out.empty() ? nullptr : parse(out, c.width);
    if (hasPrefixNames(vars)) {
      if (okTree && (!t || !fastCheckEquivalentParsed(a, t, c.width)))
        fail("Simplifier (tree result)", c);
    } else if (okText != okTree || !sameTree(t.get(), back.get())) {
      fail("Simplifier", c);
    }
  }
  printf("\n%d checked, %d failures\n", checked, failures);
  return failures != 0;
}
