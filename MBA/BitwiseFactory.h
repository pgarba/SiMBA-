// GAMBA native C++ port — BitwiseFactory.
// Mirrors external/GAMBA/src/bitwise-factory/create_bitwise.py.
#pragma once

#include <string>
#include <vector>

#include "TreeText.h"

namespace LSiMBA {
namespace MBA {

// Class for creating bitwise expressions for a given number of variables.
class BitwiseFactory {
 public:
  BitwiseFactory(int vnumber, const std::vector<std::string> *variables = nullptr,
                 bool noTable = false);

  // Creates the bitwise expression for the given truth value vector.
  // Values are int64_t: 64-bit expression values overflow int32.
  std::string createBitwise(std::vector<int64_t> vector, bool negated = false,
                            int64_t offset = 0);
  // The tokens of createBitwise(vector, negated, offset).
  Tokens createBitwiseTokens(std::vector<int64_t> vector, bool negated = false,
                             int64_t offset = 0);

 private:
  int vnumber;
  std::vector<std::string> variables;
  bool usesDefaultVars;
  std::vector<std::string> table;
  // The tables' entries as tokens, with the X[i] names (null: not built yet).
  const std::vector<Tokens> *tableTokens = nullptr;
  // Whether the names can be put into the tokens one for one: the text
  // renames X[0], X[1], ... one after another, which differs when a name
  // contains a later X[j].
  bool namesAsTokens = true;
  bool tableInit = false;
  bool noTable;

  std::string getAltVname(int i) const;
  void initTable();
  void initTable1var();
  void initTable2vars();
  void initTable3vars();
  std::string createBitwiseImpl(const std::vector<int> &vector);
  std::vector<int> getBitwiseVector(const std::vector<int64_t> &vector,
                                    int64_t offset) const;
  int getBitwiseIndexForVector(const std::vector<int64_t> &vector,
                               int64_t offset) const;
  std::string getBitwiseFromTable(const std::vector<int64_t> &vector, int64_t offset);
  std::string createBitwiseWithOffset(const std::vector<int64_t> &vector,
                                      int64_t offset);
  std::string createBitwiseUnnegated(const std::vector<int64_t> &vector,
                                     int64_t offset = 0);
  void createBitwiseUnnegatedTokens(const std::vector<int64_t> &vector,
                                    int64_t offset, Tokens &out);
};

} // namespace MBA
} // namespace LSiMBA
