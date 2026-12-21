// MSiMBA — Multi-bit (semi-linear) MBA simplifier.
// Port of external/MSiMBA/Mba.Common/MSiMBA/MultibitSiMBA.cs.
//
// Handles semi-linear MBAs: expressions that would be linear if not for
// nontrivial constants inside bitwise operands (e.g. (x&5) + (y&3)).
//
// Algorithm:
//   1. Build a multi-bit signature vector (N-bit to N-bit transform).
//   2. Check if the expression is actually linear (uniform vector) → 1-bit path.
//   3. Find an initial linear combination of conjunctions.
//   4. Refine (merge terms, recover XORs, reduce coefficients).
//   5. Try 1-bit shortcut (constant substitution + SiMBA).
//   6. Verify with fast-check.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "Node.h"
#include "TreeText.h"
#include "Parser.h"

namespace LSiMBA {
namespace MBA {

class MultibitSimplifier {
public:
  // Main entry point: simplify a semi-linear MBA expression.
  // Returns the simplified expression string, or "" on failure.
  static std::string simplify(const std::string &expr, int bitCount,
                              bool modRed = false);

  // Check if an expression is semi-linear (has constants inside bitwise ops).
  static bool isSemiLinear(const std::string &expr);
  // isSemiLinear(expr.toString()), from the tree.
  static bool isSemiLinear(const Node &expr);

  // simplify() for a tree: the result is the tree its text result parses to,
  // parse(text, bitCount) (null for "").
  static std::shared_ptr<Node> simplify(const std::shared_ptr<Node> &expr,
                                        int bitCount, bool modRed = false);

  // Check if an expression is semi-linear by inspecting the AST.
  static bool isSemiLinearAST(const std::shared_ptr<Node> &ast);

private:
  int bitCount;
  uint64_t moduloMask;
  std::shared_ptr<Node> ast;
  std::vector<std::string> variables;
  int varCount;
  uint64_t numCombinations; // 2^varCount

  // Multi-bit result vector: size = numCombinations * bitCount.
  // Layout: [bit0_comb0, bit0_comb1, ..., bit0_comb(2^t-1),
  //          bit1_comb0, bit1_comb1, ..., bit1_comb(2^t-1), ...]
  std::vector<uint64_t> resultVector;

  MultibitSimplifier(const std::string &expr, int bitCount, bool modRed);
  // From parse(expr, bitCount, modRed), which it takes over.
  MultibitSimplifier(std::shared_ptr<Node> parsed, int bitCount, bool modRed);

  // Build the multi-bit signature vector.
  void buildResultVector();

  // Check if the result vector corresponds to a linear expression.
  bool isLinearResultVector() const;

  // Check if the AST contains bitwise operations (AND, OR, XOR, NOT).
  bool hasBitwiseOps() const;

  // Check if the AST contains XOR with a constant (not handled by multi-bit).
  bool hasXorWithConstant() const;

  // Check if the AST contains any XOR (EXCL_DISJUNCTION) node.
  static bool containsXor(const std::shared_ptr<Node> &node);

  // Rewrite XOR-with-constant into AND form: x^C => x + C - 2*(x&C).
  // Returns the rewritten AST, or the original if no XOR-with-constant found.
  static std::shared_ptr<Node> rewriteXorToAnd(const std::shared_ptr<Node> &node,
                                                uint64_t moduloMask);

  // Find an initial linear combination of conjunctions (the tokens of its
  // text; empty: none).
  Tokens simplifyGeneric();

  // Try the constant substitution + 1-bit SiMBA shortcut (empty: no result).
  Tokens simplifyViaConstantSubstitution(const std::shared_ptr<Node> &ast) const;

  // simplify() on the tokens of the input's text: `parsed` is
  // parse(text, bitCount, modRed), `fresh` gives another one, `reduced` is
  // parse(text, bitCount) (for the fast checks); the result's tokens in
  // `out` (false: "").
  static bool simplifyImpl(std::shared_ptr<Node> parsed,
                           const std::function<std::shared_ptr<Node>()> &fresh,
                           const std::function<std::shared_ptr<Node>()> &reduced,
                           const Tokens &exprToks, int bitCount, bool modRed,
                           Tokens &out);

  // Get group sizes for variable combinations.
  static std::vector<int> getGroupSizes(int varCount);

  // Get all variable combinations (bitmasks).
  static std::vector<uint64_t> getVariableCombinations(int varCount);

  // Get the group size index for a variable mask.
  static uint32_t getGroupSizeIndex(const std::vector<int> &groupSizes,
                                    uint64_t varMask);

  bool modRed;
  bool hasBitwiseOps_ = false;

  // Phase-1 wall-clock budget for the multi-bit path. The cost is
  // exponential in the variable count (2^varCount * bitCount AST evaluations,
  // plus the isLinearResultVector check which rebuilds a second full vector
  // and evaluates a potentially 2^varCount-term expression). Expressions that
  // pass the loose isSemiLinear test (any nontrivial constant inside a
  // bitwise op) but contain mixed products (e.g. the 10-variable
  // obfuscatorx cases) are a dead end: they burn several seconds before
  // returning "". The budget caps that dead end; genuine semi-linear cases
  // (the msimba dataset, ~ms each) finish far below it. 0 disables.
  //
  // Counted in evaluated AST nodes, not milliseconds: a wall-clock budget
  // made the result depend on machine load (the same expression simplified
  // on an idle machine and gave up under a parallel batch), so Saturn's
  // lifts were not reproducible. MBASIMBA_MSIMBA_BUDGET_OPS overrides;
  // MBASIMBA_MSIMBA_BUDGET_MS=0 still disables.
  double budgetMs = 0;
  uint64_t budgetOps = 0;
  mutable uint64_t opsUsed = 0;  // also counted by const checks
  bool overBudget() const { return budgetOps && opsUsed > budgetOps; }
  bool budgetExceeded = false;

  // Subtract a coefficient from the result vector.
  void subtractCoeff(uint64_t coeff, int firstStart, int width,
                     bool onlyOneVar, uint64_t trueMask, int bitIndex);

  // Build a conjunction (AND of variables) from a variable mask.
  std::shared_ptr<Node> conjunctionFromVarMask(uint64_t varMask) const;

  // Build a term: coeff * (mask & conjunction).
  std::shared_ptr<Node> term(const std::shared_ptr<Node> &conj,
                             uint64_t coeff, uint64_t mask) const;

  // Cost metric: string length.
  static int cost(const std::string &expr);

  // Normalize: convert a + b*x (where a == -b mod 2^N) to b*~x.
  static std::shared_ptr<Node> normalizeNegatedSum(const std::shared_ptr<Node> &node,
                                                    uint64_t moduloMask);
};

} // namespace MBA
} // namespace LSiMBA
