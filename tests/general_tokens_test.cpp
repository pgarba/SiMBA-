// Pins the general simplifier's exact results (simplifyMba) on small
// expressions: powers, sums of products (the quadratic expansion), a shift
// whose linear part is its first operand (a regression: the linear part of a
// shift is the whole shift, as partToString prints it), and checks that the
// tree entry gives the tree of the text entry's result, and that each
// result is equivalent to its input (the 64-bit rotate result was pinned
// with its shift operands swapped, 32>>(...), before that was fixed). The
// expected results come from the version that built its expressions as
// strings.
#include "MBA/GeneralSimplifier.h"
#include "MBA/Parser.h"
#include "MBA/TreeText.h"
#include "MBA/Verify.h"

#include <cstdio>
#include <string>

using namespace LSiMBA::MBA;

static const char *const kExprs[] = {
    "(x+y)**x",
    "(x+2*y)**3+x",
    "(x&y)**2+(x|y)",
    "x**(x+y)",
    "(x+y+(x&y))**2-(x^y)",
    "~(x+y)**2",
    "-(2*x+y)**(x&y)",
    "(x-y)**(y+1)*(x|y)",
    "x*y+(x|y)*(x&y)-2*x*y",
    "(x&y)*(x|y)+(x&~y)*(~x&y)",
    "3*x*y+2*(x&y)*y-x*(x|y)",
    "(x^y)*(x&y)+(x|y)*(x|y)",
    "2*(x+y)*(x-y)-2*x*x+2*y*y+z",
    "(((((x + 5610100774807237061) ^ 12906354758612225394) + 10072043083552405557) ^ 14887247549634619895) * 4294967296) | (((((x + 5610100774807237061) ^ 12906354758612225394) + 10072043083552405557) ^ 14887247549634619895) >> 32)",
};

struct Pinned {
  int width, expr;
  const char *result;
};

static const Pinned kPinned[] = {
    {64, 0, "(x+y)**x"},
    {64, 1, "x+(x+2*y)**3"},
    {64, 2, "(x&y)**2+(x|y)"},
    {64, 3, "x**(x+y)"},
    {64, 4, "(x&y)**2-(x^y)+y*(2*x+y+2*(x&y))+x*(x+2*(x&y))"},
    {64, 5, "~y**2+x*(-x-2*y)"},
    {64, 6, "-(2*x+y)**(x&y)"},
    {64, 7, "(x-y)**(-~y)*(x|y)"},
    {64, 8, "(-x+(x&y))*(~x&y)"},
    {64, 9, "x*y"},
    {64, 10, "x*(3*y-(x|y))+2*y*(x&y)"},
    {64, 11, "x*(y+(x|y))+y*(~x&y)-(x&y)**2"},
    {64, 12, "z"},
    {64, 13, "4294967296*(927377911^227686453+(-1405022862^1552380357+x))|((-3559496524074931721^-8374700990157146059+(-5540389315097326222^5610100774807237061+x))>>32)"},
    {8, 0, "(x+y)**x"},
    {8, 1, "x+(x+2*y)**3"},
    {8, 2, "(x&y)**2+(x|y)"},
    {8, 3, "x**(x+y)"},
    {8, 4, "(x&y)**2-(x^y)+y*(2*x+y+2*(x&y))+x*(x+2*(x&y))"},
    {8, 5, "~y**2+x*(-x-2*y)"},
    {8, 6, "-(2*x+y)**(x&y)"},
    {8, 7, "(x-y)**(-~y)*(x|y)"},
    {8, 8, "(-x+(x&y))*(~x&y)"},
    {8, 9, "x*y"},
    {8, 10, "x*(3*y-(x|y))+2*y*(x&y)"},
    {8, 11, "x*(y+(x|y))+y*(~x&y)-(x&y)**2"},
    {8, 12, "z"},
    {8, 13, "0"},
};

int main() {
  int failures = 0, checked = 0;
  for (const Pinned &p : kPinned) {
    ++checked;
    std::string got = simplifyMba(kExprs[p.expr], p.width, false, false, -1, 25);
    if (got != p.result) {
      std::printf("FAIL %s (width %d): %s, expected %s\n", kExprs[p.expr], p.width,
                  got.c_str(), p.result);
      ++failures;
      continue;
    }
    // The tree entry: the tree of the text entry's result on the tree's text.
    auto tree = parse(kExprs[p.expr], p.width);
    if (!tree)
      continue;
    auto result = parse(got, p.width);
    if (!result || !fastCheckEquivalentParsed(tree, result, p.width)) {
      std::printf("FAIL not equivalent %s (width %d): %s\n", kExprs[p.expr], p.width,
                  got.c_str());
      ++failures;
    }
    std::string viaText = simplifyMba(tree->toString(), p.width, false, false, -1, 25);
    auto direct = simplifyMba(tree, p.width, false, false, -1, 25);
    auto expected = viaText.empty() ? nullptr : parse(viaText, p.width);
    if (!sameTree(direct.get(), expected.get())) {
      std::printf("FAIL tree entry %s (width %d): %s, expected %s\n", kExprs[p.expr],
                  p.width, direct ? direct->toString().c_str() : "(null)",
                  viaText.c_str());
      ++failures;
    }
  }
  std::printf("%d checked, %d failures\n", checked, failures);
  return failures ? 1 : 0;
}
