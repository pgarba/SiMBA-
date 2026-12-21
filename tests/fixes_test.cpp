// Regression tests for bugs fixed together:
// - the general simplifier swapped the operands of >> / / % (the linear
//   operands of a mixed node were moved to the front: ((x+5)^12)>>4 became
//   4>>((x+5)^12)); at 16 bits the swapped shift also aborted on an
//   oses_slow expression (vector index assertion);
// - eval read a decimal number wider than the expression's width with
//   APInt(width, text, 10), which asserts (an e* data set at 16 bits);
// - names one of which is a prefix of another were misread: the text reader
//   took the first listed name that matches (x1 as x followed by 1) and the
//   legacy simplifier renamed x inside x1 (x1+x gave 1+11*x);
// - a Z3 proof near the rlimit gave different verdicts depending on the
//   proofs before it in the process (the prover's context was kept);
// - powers were evaluated by multiplying exponent times (forever for a
//   variable exponent on random 64-bit inputs);
// and the shift fold that keeps ((x>>32) at 8 bits) == 0: a shift by a
// constant >= the width is 0.
#include "MBA/GeneralSimplifier.h"
#include "MBA/Parser.h"
#include "MBA/Verify.h"
#include "ShuttingYard.h"
#include "Simplifier.h"
#include "Z3Prover.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace LSiMBA::MBA;

static int failures = 0, checked = 0;

static void fail(const std::string &what) {
  printf("FAIL %s\n", what.c_str());
  ++failures;
}

// The general simplifier's result for `text` is equivalent to it.
static void generalRight(const std::string &text, int w) {
  ++checked;
  auto in = parse(text, w);
  std::string r = simplifyMba(text, w, false, false, -1, 10);
  auto out = r.empty() ? nullptr : parse(r, w);
  if (!in || (out && !fastCheckEquivalentParsed(in, out, w)))
    fail("general " + std::to_string(w) + ": " + text + " -> " + r);
}

static void generalGives(const std::string &text, int w, const std::string &want) {
  ++checked;
  std::string r = simplifyMba(text, w, false, false, -1, 10);
  if (r != want)
    fail("general " + std::to_string(w) + ": " + text + " -> " + r + ", want " + want);
}

static std::string firstExpr(const std::string &file, int index) {
#ifdef SIMBA_DATA_DIR
  std::ifstream in(std::string(SIMBA_DATA_DIR) + "/" + file);
  std::string line;
  int i = 0;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#')
      continue;
    if (++i == index)
      return line.substr(0, line.find_first_of(",\t\r"));
  }
#else
  (void)file;
  (void)index;
#endif
  return "";
}

int main() {
  // >> / / %: operand order.
  for (int w : {64, 16, 8}) {
    for (const char *e : {"x|((x^12)>>4)", "((x+5)^12)>>4", "x|((x+5^12)>>32)",
                          "x+((x*y+3)/(x&y))", "(x&y)+((x*x+y)%7)",
                          "(x|y)-((x*y+(x&y))>>3)"})
      generalRight(e, w);
  }
  {
    ++checked;
    auto n = parse("((x+5)^12)>>4", 64);
    std::string before = n->toString();
    n->markLinear();
    if (n->toString() != before)
      fail("markLinear reordered " + before + " to " + n->toString());
  }
  // The oses_slow expression that aborted at 16 bits.
  std::string oses = firstExpr("CoBRA/oses/oses_slow.txt", 4);
  if (!oses.empty())
    for (int w : {16, 64})
      generalRight(oses, w);

  // Shifts by a constant >= the width.
  generalGives("x>>8", 8, "0");
  generalGives("(x+y)>>200", 16, "0");
  generalGives("z+((x+y)>>200)", 16, "z");
  generalGives("(x+y)>>3", 16, "x+y>>3");

  // Decimal numbers wider than the width.
  {
    ++checked;
    llvm::SmallVector<llvm::APInt, 2> par = {llvm::APInt(16, 3)};
    bool ok = true;
    llvm::APInt a = eval("18446744073709551615*X[0]+65537", par, 16, nullptr, &ok);
    llvm::APInt b = evalText("18446744073709551615*X[0]+65537", par, 16, nullptr, &ok);
    // -1*3 + 1 mod 2^16
    if (!ok || a != llvm::APInt(16, 65534) || b != a)
      fail("wide decimal: " + std::to_string(a.getZExtValue()));
    ++checked;
    std::string out;
    LSiMBA::Simplifier s(16, false, std::string("18446744073709551615*x+(x&y)+(x|y)"));
    if (!s.simplify(out, false, true) || out != "y")
      fail("wide decimal simplify: " + out);
  }

  // Names one of which is a prefix of another.
  {
    ++checked;
    std::vector<std::string> vars = {"x", "x1"};
    std::string a = "x1+x", b = "x+x1", c = "2*x";
    if (!proveReplacement(a, b, 64, vars))
      fail("prefix names: x1+x == x+x1 not proven");
    std::vector<std::string> vars2 = {"x", "x1"};
    if (proveReplacement(a, c, 64, vars2))
      fail("prefix names: x1+x == 2*x proven");
    // Read as x followed by 1, x1 left x and 1 on the stack and was 1: the
    // prover "proved" x1 == 1 and x1+x == x+1.
    const char *pairs[][3] = {{"x1", "1", "0"}, {"x1+x", "x+1", "0"},
                              {"x1", "x", "0"}, {"x1", "x1", "1"}};
    for (auto &p : pairs) {
      ++checked;
      std::string l = p[0], r = p[1];
      std::vector<std::string> v = {"x", "x1"};
      if (proveReplacement(l, r, 64, v) != (p[2][0] == '1'))
        fail(std::string("prefix names: ") + p[0] + " == " + p[1] + " wrong verdict");
    }
    for (const char *e : {"x1+x", "(x1^x)+2*(x1&x)", "x10+x1+x"}) {
      ++checked;
      std::string out;
      LSiMBA::Simplifier s(64, false, std::string(e));
      bool ok = s.simplify(out, false, true);
      auto in = parse(e, 64), res = out.empty() ? nullptr : parse(out, 64);
      if (!ok || !res || !fastCheckEquivalentParsed(in, res, 64))
        fail(std::string("prefix names simplify: ") + e + " -> " + out);
    }
  }

  // The same proof three times in a row gives the same verdict.
  std::string e5 = firstExpr("e5_3vars.txt", 9);
  if (!e5.empty()) {
    ++checked;
    std::string text = parse(e5, 64)->toString();
    int verdicts[3];
    for (int &v : verdicts) {
      std::string a = text, b = "3735936685*~x";
      std::vector<std::string> vars = {"x", "y", "z"};
      v = proveReplacement(a, b, 64, vars);
    }
    if (verdicts[0] != verdicts[1] || verdicts[1] != verdicts[2])
      fail("verdicts depend on earlier proofs: " + std::to_string(verdicts[0]) +
           std::to_string(verdicts[1]) + std::to_string(verdicts[2]));
  }

  // Powers with a variable exponent evaluate quickly (and right).
  {
    ++checked;
    auto t0 = std::chrono::steady_clock::now();
    auto a = parse("x**(x+y)", 64), b = parse("x**(y+x)", 64), c = parse("x**(x+y+1)", 64);
    bool same = fastCheckEquivalentParsed(a, b, 64);
    bool differ = !fastCheckEquivalentParsed(a, c, 64);
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!same || !differ || s > 5)
      fail("variable exponent: same " + std::to_string(same) + " differ " +
           std::to_string(differ) + " in " + std::to_string(s) + " s");
    ++checked;
    auto n = parse("x**y", 8);
    std::vector<std::string> names = {"x", "y"};
    n->enumerateVariables(names);
    std::vector<uint64_t> par = {3, 200};
    // 3**200 mod 256
    uint64_t want = 1;
    for (int i = 0; i < 200; ++i)
      want = want * 3 % 256;
    if (n->eval(par) != want)
      fail("3**200 mod 256: " + std::to_string(n->eval(par)));
  }

  printf("%d checked, %d failures\n", checked, failures);
  return failures != 0;
}
