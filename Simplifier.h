#ifndef SIMPLIFIER_H
#define SIMPLIFIER_H

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <cstdint>

#include <llvm/ADT/APInt.h>

#include "splitmix64.h"
#include "MBA/TreeText.h"

// LSimba namespace
namespace LSiMBA {

namespace MBA {
class Node;
}

const std::string VarAndConstsRegEx = "[0]?[a-zA-Z][a-zA-Z0-9_]*";

class Simplifier {
public:
  Simplifier(int bitCount, bool runParallel, const std::string &expr);

  Simplifier(int bitCount, bool runParallel, int VNumber,
             std::vector<llvm::APInt> ResultVector);

  /// From a tree, without printing it: the variables are the tree's names
  /// (sorted as from the text) and the truth table is the tree's value.
  Simplifier(int bitCount, bool runParallel,
             const std::shared_ptr<MBA::Node> &expr);

  static bool simplify_linear_mba(std::string &expr, std::string &simp_expr,
                                  int bitCount = 64, bool useZ3 = false,
                                  bool checkLinear = false,
                                  bool fastCheck = true,
                                  bool runParallel = true);

  // Some helpers
  static std::string strip(const std::string &inpt);

  static void replaceAllStrings(std::string &str, const std::string &from,
                                const std::string &to);

  static std::vector<std::string> getVariables(std::string &expr);

  bool simplify(std::string &simp_exp, bool useZ3, bool fastCheck);

  /// simplify() with the result as a tree: the tree the text result parses
  /// to (MBA::parse(text, bitCount)), built without the text.
  bool simplify(std::shared_ptr<MBA::Node> &simp, bool useZ3, bool fastCheck);

  bool external_simplifier(llvm::StringRef expr, std::string &simp_exp,
                           bool useZ3, bool fastCheck,
                           const llvm::StringRef ExternalSimplifierPath,
                           int BitWidth, bool Debug);

private:
  // The result: a sum of terms, each a constant, an entry of the bitwise
  // list (its outer negation possibly toggled) or a conjunction of
  // variables, the last two with an optional coefficient. It renders as the
  // text the simplifier has always written and as the tree that text parses
  // to.
  struct Term {
    enum Kind { Constant, Entry, Conjunction } kind = Constant;
    uint64_t value = 0;    // the constant, or the coefficient
    bool hasCoeff = false; // Entry, Conjunction: value is a coefficient
    int listVars = 0;      // Entry: the bitwise list (1, 2 or 3 variables)
    int entry = 0;         // Entry: index into that list
    bool toggle = false;   // Entry: its outer '~' added or removed
    std::vector<int> vars; // Entry: variable of X[k]; Conjunction: variables
  };
  struct LinComb {
    std::vector<Term> terms;
    bool bare = false; // one term, written without its outer parentheses
    bool empty() const { return terms.empty(); }
  };

  // The input tree (a copy numbered by originalVariables) when built from a
  // tree; null when built from text.
  std::shared_ptr<MBA::Node> inputTree;

  bool RunParallel;

  int MaxThreadCount;

  std::vector<int64_t> groupsizes;

  int bitCount;

  llvm::APInt modulus;

  std::vector<std::string> originalVariables;

  std::string originalExpression;

  int vnumber;

  std::vector<llvm::APInt> resultVector;

  std::vector<llvm::APInt> initialResultVector;

  SplitMix64 SP64;

  void init(int bitCount, bool runParallel, const std::string &expr);

  std::map<int64_t, std::string> varMap;
  std::string &get_vname(int i);

  void fillResultSet(std::vector<llvm::APInt> &resultSet,
                     std::vector<llvm::APInt> &inputVector);

  llvm::APInt mod_red(const llvm::APInt &n, bool Signed = false);

  void parse_and_replace_variables();

  void init_groupsizes();

  void set_initial_result_vector();

  void init_result_vector();

  void init_result_vector_parallel();

  void replace_variables_back(std::string &expr);

  const std::vector<std::string> &get_bitwise_list();

  int get_bitwise_index_for_vector(std::vector<llvm::APInt> &vector,
                                   int offset);

  int get_bitwise_index(int offset);

  bool is_sum_modulo(const llvm::APInt &s1, const llvm::APInt &s2,
                     const llvm::APInt &a);

  bool is_double_modulo(llvm::APInt &a, llvm::APInt &b);

  void append_term_refinement(LinComb &expr, const llvm::APInt &r1,
                              bool IsrAlt, const llvm::APInt &rAlt);

  LinComb expression_for_each_unique_value(std::vector<llvm::APInt> &resultSet);

  LinComb try_find_negated_single_expression(std::vector<llvm::APInt> &resultSet);

  LinComb try_eliminate_unique_value(std::vector<llvm::APInt> &uniqueValues);

  void try_refine(LinComb &expr);

  void append_conjunction(LinComb &expr, const llvm::APInt &coeff,
                          std::vector<int> &variables);

  bool are_variables_true(int n, std::vector<int> &variables, int start = 0);

  void subtract_coefficient(const llvm::APInt &coeff, int firstStart,
                            std::vector<int> &variables);

  LinComb simplify_generic();

  void try_simplify_fewer_variables(LinComb &expr);

  LinComb simplify_one_value(std::vector<llvm::APInt> &resultSet);

  // The algorithm, before the checks.
  LinComb simplifyLinComb();

  // The text of `e` with the variables as X[i] (xNames) or by their names.
  std::string render(const LinComb &e, bool xNames);
  // The tokens of render(e, false).
  MBA::Tokens renderTokens(const LinComb &e);
  // The tree MBA::parse(render(e, false), bitCount, reduceConstants) gives.
  std::shared_ptr<MBA::Node> buildTree(const LinComb &e, bool reduceConstants);
  // Whether render(e, ...) starts with '(' and ends with ')'.
  bool wrapped(const LinComb &e) const;
  std::string termText(const Term &t, bool xNames);
  std::string entryText(const Term &t) const;
  std::string nameOf(int i, bool xNames);

  // probably_equivalent between the input tree and `e`.
  bool probably_equivalent_tree(const LinComb &e);

  void get_variable_combinations(std::vector<std::vector<int>> &comb);

  static std::vector<std::string> rex(std::string &expr,
                                      const std::string &regex);

  void replace_all(std::string &str, const std::string &from,
                   const std::string &to);

  bool probably_equivalent(std::string &expr0, std::string &expr1);
  bool probably_equivalent_parallel(std::string &expr0, std::string &expr1);

  bool verify_mba_unsat(std::string &expr0, std::string &expr1);
};
} // namespace LSiMBA

#endif // SIMPLIFIER_H