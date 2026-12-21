// Checks the tree path of the core route against the text path it replaces:
// RouteSimplifyTree against RouteSimplify, the legacy Simplifier from a tree
// against the one from text, MBAChecker::check_tree, the tree classifiers
// (checkLinear, isSemiLinear) and the tree fast check. The tree results must
// be the trees the text results parse to.
//
// Inputs: a few inline expressions of every class, plus the first lines of
// some data sets when SIMBA_DATA_DIR is set.
#include "MBA/LinearSimplifier.h"
#include "MBA/MultibitSimplifier.h"
#include "MBA/Parser.h"
#include "MBA/TreeText.h"
#include "MBA/Verify.h"
#include "MBAChecker.h"
#include "Simplifier.h"
#include "SimplifierRouter.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

using namespace LSiMBA;

static int failures = 0;
static int checked = 0;
static int verdicts[5] = {}; // by RouteResult of the tree route

static void fail(const char *what, const std::string &e, int width,
                 const std::string &detail = "") {
  ++failures;
  std::printf("FAIL %s (width %d): %s %s\n", what, width, e.c_str(),
              detail.c_str());
}

static std::string text(const std::shared_ptr<MBA::Node> &n) {
  return n ? n->toString() : std::string("<null>");
}

static void checkOne(const std::string &e, int width) {
  auto tree = MBA::parse(e, width);
  if (tree == nullptr)
    return;
  ++checked;
  std::string printed = tree->toString();

  // Classifiers.
  if (MBA::checkLinear(*tree, width) != MBA::checkLinear(printed, width))
    fail("checkLinear", e, width);
  if (MBA::MultibitSimplifier::isSemiLinear(*tree) !=
      MBA::MultibitSimplifier::isSemiLinear(printed))
    fail("isSemiLinear", e, width);
  MBAChecker c1, c2;
  bool linear = c1.check_expression(printed);
  if (c2.check_tree(*tree) != linear)
    fail("check_tree", e, width);

  // The legacy linear simplifier.
  if (linear) {
    std::string out;
    Simplifier fromText(width, false, printed);
    bool okText = fromText.simplify(out, false, true);
    std::shared_ptr<MBA::Node> outTree;
    Simplifier fromTree(width, false, tree);
    bool okTree = fromTree.simplify(outTree, false, true);
    if (okText != okTree)
      fail("Simplifier verdict", e, width);
    else if (okText &&
             !MBA::sameTree(MBA::parse(out, width).get(), outTree.get()))
      fail("Simplifier result", e, width, out + " vs " + text(outTree));
  }

  // The router, in auto mode as the core calls it.
  ScopedSimplifierChoice scope("auto");
  std::string outText;
  RouteResult rText = RouteSimplify(printed, outText, width, false, true, false,
                                    /*autoFallback=*/false);
  std::shared_ptr<MBA::Node> outTree;
  RouteResult rTree = RouteSimplifyTree(tree, outTree, width, false, true, false,
                                        /*autoFallback=*/false);
  if (int(rTree) >= 0 && int(rTree) < 5)
    ++verdicts[int(rTree)];
  if (rText != rTree)
    fail("route verdict", e, width,
         std::to_string(int(rText)) + " vs " + std::to_string(int(rTree)));
  else if (rText == RouteResult::SUCCESS &&
           !MBA::sameTree(MBA::parse(outText, width).get(), outTree.get()))
    fail("route result", e, width, outText + " vs " + text(outTree));

  // The fast check on trees (the input against itself and against the
  // route's result).
  if (!MBA::fastCheckEquivalent(*tree, *tree, width, 100, true))
    fail("fastCheck self", e, width);
  if (outTree && MBA::fastCheckEquivalent(*tree, *outTree, width, 100, true) !=
                     MBA::fastCheckEquivalent(printed, outTree->toString(), width,
                                              100, true))
    fail("fastCheck", e, width);
}

static std::vector<std::string> readData(const std::string &path, int max) {
  std::vector<std::string> out;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line) && int(out.size()) < max) {
    if (line.empty() || line[0] == '#')
      continue;
    size_t cut = line.find_first_of(",\t");
    out.push_back(cut == std::string::npos ? line : line.substr(0, cut));
  }
  return out;
}

int main() {
  std::vector<std::string> exprs = {
      // linear
      "(x^y)+2*(x&y)",
      "2*(x|y)-(x^y)-(~x&y)-(x&~y)",
      "-(x&~y)+(x|y)-(~x&y)",
      "3*(x&y&z)-(x|~z)+7",
      "x+y-(x|y)",
      "~x+1",
      // semi-linear (constants inside bitwise operations)
      "(x&12)+(x&~12)",
      "(x^5)+2*(x&5)-5",
      // nonlinear
      "(x&y)*(x|y)+(x&~y)*(~x&y)",
      "x*y+(x|y)*(x&y)-2*x*y",
      "x**2+2*x*y+y**2-(x+y)*(x+y)",
      // too small to route
      "x",
      "5",
  };
  for (auto &e : exprs)
    for (int width : {64, 16, 8})
      checkOne(e, width);

#ifdef SIMBA_DATA_DIR
  // At 64 bits only: the data sets' 64-bit constants are not reduced when
  // parsed at narrower widths (a known parser issue).
  exprs.clear();
  const std::string dir = SIMBA_DATA_DIR;
  for (const char *f : {"/e1_3vars.txt", "/e2_3vars.txt", "/e4_2vars.txt",
                        "/pldi_dataset_linear_MBA.txt",
                        "/pldi_dataset_nonpoly_MBA.txt",
                        "/CoBRA/msimba.txt", "/CoBRA/permutation64.txt"})
    for (auto &e : readData(dir + f, 15))
      exprs.push_back(e);
  for (auto &e : exprs)
    checkOne(e, 64);
#endif

  std::printf("%d checked, %d failures; route verdicts by RouteResult:",
              checked, failures);
  for (int v : verdicts)
    std::printf(" %d", v);
  std::printf("\n");
  return failures == 0 ? 0 : 1;
}
