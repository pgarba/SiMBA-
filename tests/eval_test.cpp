// Checks eval() (expressions compiled once, then evaluated) against
// evalText() (the values written into the text, which is then read) on
// expressions with every operator the tokenizer reads, on random values.
#include "ShuttingYard.h"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/StringExtras.h>

#include <cstdio>
#include <random>
#include <string>
#include <vector>

using llvm::APInt;

static int failures = 0;

static void check(const std::string &expr, unsigned vars, int width,
                  std::mt19937_64 &rng, unsigned varWidth = 0) {
  for (int round = 0; round < 64; ++round) {
    llvm::SmallVector<APInt, 8> par;
    for (unsigned i = 0; i < vars; ++i) {
      unsigned w = varWidth ? varWidth : unsigned(width);
      uint64_t v = round < 4 ? (round & (1u << (i % 2))) ? ~0ull : 0
                             : rng();
      par.push_back(APInt(w, v, false, /*implicitTrunc=*/true));
    }
    int opsA = -1, opsB = -1;
    bool okA = false, okB = false;
    APInt a = eval(expr, par, width, &opsA, &okA);
    APInt b = evalText(expr, par, width, &opsB, &okB);
    if (okA != okB || (okA && (a != b || opsA != opsB))) {
      std::printf("FAIL %s (width %d): %s vs %s, ops %d vs %d, ok %d vs %d\n",
                  expr.c_str(), width, llvm::toString(a, 16, false).c_str(),
                  llvm::toString(b, 16, false).c_str(), opsA, opsB, okA, okB);
      ++failures;
      return;
    }
  }
  std::printf("PASS %s (width %d)\n", expr.c_str(), width);
}

int main() {
  std::mt19937_64 rng(7);
  const std::vector<std::pair<std::string, unsigned>> exprs = {
      {"X[0]+X[1]", 2},
      {"(X[0]^X[1])+2*(X[0]&X[1])", 2},
      {"-X[0]", 1},
      {"--X[0]", 1},
      {"-~-X[0]", 1},
      {"~!X[0]+!X[1]", 2},
      {"X[0]-X[1]-X[2]", 3},
      {"X[0]-(X[1]-X[2])", 3},
      {"3*X[0]-5*~(X[1]|X[2])+17", 3},
      {"X[0]**3+X[1]**2", 2},
      {"X[0]<<3", 1},
      {"X[0]>>X[1]", 2},
      {"X[0]/X[1]+X[0]%X[1]", 2},
      {"X[0]/0", 1},
      {"(X[0]<=uX[1])+2*(X[0]<=sX[1])", 2},
      {"sext[8:64](X[0])+zext[16:64](X[1])", 2},
      {"X[10]+X[1]*X[9]", 11},
      {"2X[0]", 1},   // a variable next to a number: the text reading
      {"X[0]2", 1},
      {"X[0]+Y", 1},  // cannot be read
      {"X[2]", 1},    // a variable with no value
  };
  for (auto &[e, n] : exprs)
    for (int w : {8, 32, 64})
      check(e, n, w, rng);
  // Constants as wide as the width.
  check("18446744073709551615*X[0]+9223372036854775808", 1, 64, rng);
  check("255*X[0]+128", 1, 8, rng);
  // Narrow variables are sign-extended to the width.
  check("X[0]+X[1]", 2, 64, rng, 8);
  check("~X[0]&X[1]", 2, 32, rng, 16);
  std::printf("%d failures\n", failures);
  return failures != 0;
}
