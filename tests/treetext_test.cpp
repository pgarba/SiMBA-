// Checks the text-free reparse / printedLength / printsEqual (MBA/TreeText.h)
// against printing the tree and parsing the text, on random trees with every
// node type the printer writes and on the parser's corner cases.
#include "MBA/BitwiseFactory.h"
#include "MBA/Parser.h"
#include "MBA/TreeText.h"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace LSiMBA::MBA;

static int failures = 0;
static int checked = 0;

static std::string text(const Node &n, const std::vector<std::string> *names = nullptr) {
  return const_cast<Node &>(n).toString(false, -1, names);
}

static void check(const std::shared_ptr<Node> &n,
                  const std::vector<std::string> *names = nullptr) {
  ++checked;
  std::string s = text(*n, names);
  for (int width : {8, 64})
    for (bool reduce : {false, true}) {
      auto viaText = parse(s, width, reduce);
      auto direct = reparse(*n, width, reduce, names);
      if (!sameTree(viaText.get(), direct.get())) {
        std::printf("FAIL reparse %s (width %d, reduce %d): %s\n", s.c_str(),
                    width, reduce, direct ? text(*direct).c_str() : "(null)");
        ++failures;
        return;
      }
    }
  if (!names && printedLength(*n) != s.size()) {
    std::printf("FAIL printedLength %s: %zu\n", s.c_str(), printedLength(*n));
    ++failures;
  }

  // The owned tokens: of the tree, and lexed from its text.
  Tokens toks, lexed;
  treeTokens(*n, toks, names);
  bool lexOk = lexTokens(s, lexed);
  if (renderTokens(toks) != s || tokensLength(toks) != s.size() ||
      tokensFront(toks) != s.front() || tokensBack(toks) != s.back() ||
      (lexOk && renderTokens(lexed) != s)) {
    std::printf("FAIL tokens %s: %s\n", s.c_str(), renderTokens(toks).c_str());
    ++failures;
    return;
  }
  for (int width : {8, 64})
    for (bool reduce : {false, true}) {
      auto viaText = parse(s, width, reduce);
      if (!sameTree(viaText.get(), parseTokens(toks, width, reduce).get()) ||
          (lexOk && !sameTree(viaText.get(), parseTokens(lexed, width, reduce).get()))) {
        std::printf("FAIL parseTokens %s (width %d, reduce %d)\n", s.c_str(), width,
                    reduce);
        ++failures;
        return;
      }
    }
}

// BitwiseFactory's tokens against its text, for random truth vectors, with
// and without the tables, and names that the text's one-after-another
// renaming treats specially.
static void checkBitwiseFactory(std::mt19937_64 &rng) {
  std::vector<std::vector<std::string>> nameSets = {
      {}, {"a", "b", "c", "d", "e"}, {"X[0]", "X[1]", "X[2]", "X[3]", "X[4]"},
      {"X[1]", "X[2]", "X[0]", "q", "r"}, {"yX[2]", "b", "c", "d", "e"}};
  for (int vnumber = 1; vnumber <= 5; ++vnumber)
    for (auto &names : nameSets)
      for (bool noTable : {false, true}) {
        std::vector<std::string> vars(names.begin(),
                                      names.begin() + (names.empty() ? 0 : vnumber));
        BitwiseFactory f(vnumber, names.empty() ? nullptr : &vars, noTable);
        for (int i = 0; i < 200; ++i) {
          std::vector<int64_t> v(size_t(1) << vnumber);
          int64_t offset = int64_t(rng() % 3);
          for (auto &x : v)
            x = rng() % 2 ? offset : offset + 1 + int64_t(rng() % 2);
          bool negated = rng() % 2;
          ++checked;
          std::string want = f.createBitwise(v, negated, offset);
          std::string got = renderTokens(f.createBitwiseTokens(v, negated, offset));
          if (want != got) {
            std::printf("FAIL createBitwiseTokens (%d vars, noTable %d): %s vs %s\n",
                        vnumber, noTable, want.c_str(), got.c_str());
            ++failures;
            return;
          }
        }
      }
}

static std::shared_ptr<Node> leaf(std::mt19937_64 &rng, int width) {
  auto pick = rng() % 10;
  if (pick < 5) {
    auto n = std::make_shared<Node>(NodeType::VARIABLE, width);
    static const char *names[] = {"x0", "x1", "y", "X[2]", "v_3"};
    n->vname = names[rng() % 5];
    return n;
  }
  auto n = std::make_shared<Node>(NodeType::CONSTANT, width);
  static const int64_t small[] = {0, 1, -1, 2, -2, 7, -100};
  switch (rng() % 4) {
  case 0: n->constant = MBAOps::fromSigned(small[rng() % 7]); break;
  case 1: n->constant = MBAValue(128, rng()); break; // above 2^63 too
  case 2: n->constant = MBAOps::fromSigned(int64_t(rng())); break;
  default: n->constant = MBAValue(64, rng()); break; // not 128 bits wide
  }
  return n;
}

static std::shared_ptr<Node> tree(std::mt19937_64 &rng, int depth, int width) {
  if (depth == 0 || rng() % 4 == 0)
    return leaf(rng, width);
  static const NodeType types[] = {
      NodeType::POWER,       NodeType::NEGATION,         NodeType::PRODUCT,
      NodeType::SUM,         NodeType::CONJUNCTION,      NodeType::EXCL_DISJUNCTION,
      NodeType::INCL_DISJUNCTION, NodeType::PRODUCT,     NodeType::SUM};
  NodeType t = types[rng() % 9];
  auto n = std::make_shared<Node>(t, width);
  size_t count = t == NodeType::POWER      ? 2
                 : t == NodeType::NEGATION ? 1
                                           : 1 + rng() % 3;
  for (size_t i = 0; i < count; ++i)
    n->children.push_back(tree(rng, depth - 1, width));
  // Products led by -1, the printer's special case.
  if (t == NodeType::PRODUCT && rng() % 3 == 0) {
    auto m = std::make_shared<Node>(NodeType::CONSTANT, width);
    m->constant = MBAOps::fromSigned(-1);
    n->children.insert(n->children.begin(), m);
  }
  return n;
}

int main() {
  // The parser's corner cases, as trees.
  for (const char *s :
       {"x", "-x", "--x", "-1*x", "-(x+y)", "~-5", "-5", "x*-3", "-3*x",
        "a+(b+c)", "(a+b)+c", "a-(b-c)", "(x*y)*z", "x*(y*z)", "-x*y",
        "x-y*z", "x-5", "x+-5", "2**x", "x**2", "(x**2)**3", "~x**2",
        "(-3)**x", "x**(-3)", "(x&y)&z", "x&(y&z)", "x^y^z", "x|(y|z)",
        "~(x&y)", "~~x", "-~x", "~(-x)", "1-1*x", "-1*-1*x", "-1*1",
        "X[0]&~X[1]", "3*(x&y)+(x|z)-~y", "0", "-0"}) {
    auto n = parse(s, 64, false);
    if (!n) {
      std::printf("skip %s (does not parse)\n", s);
      continue;
    }
    check(n);
  }

  std::mt19937_64 rng(1234);
  for (int i = 0; i < 20000; ++i)
    check(tree(rng, 1 + i % 5, i % 2 ? 64 : 8));

  // Variable names given by index (toString's varNames).
  std::vector<std::string> names = {"a", "b[3]", "c_d"};
  for (int i = 0; i < 2000; ++i) {
    auto n = tree(rng, 3, 64);
    std::vector<std::string> vars;
    n->collectAndEnumerateVariables(vars);
    if (vars.size() > names.size())
      continue;
    check(n, &names);
  }

  // printsEqual against comparing the text: a tree and its reparse print
  // alike; two random trees mostly do not.
  for (int i = 0; i < 5000; ++i) {
    auto a = tree(rng, 3, 64);
    auto b = i % 2 ? reparse(*a, 64) : tree(rng, 3, 64);
    if (!b)
      continue;
    ++checked;
    if (printsEqual(*a, *b) != (text(*a) == text(*b))) {
      std::printf("FAIL printsEqual %s vs %s\n", text(*a).c_str(), text(*b).c_str());
      ++failures;
    }
  }

  // Trees the token path leaves to the text: a shift node, a name the parser
  // would split.
  auto shift = std::make_shared<Node>(NodeType::RSHIFT, 64);
  shift->children = {parse("x", 64), parse("3", 64)};
  check(shift);
  auto odd = std::make_shared<Node>(NodeType::VARIABLE, 64);
  odd->vname = "x y";
  check(odd);

  checkBitwiseFactory(rng);

  std::printf("%d checked, %d failures\n", checked, failures);
  return failures ? 1 : 0;
}
