// GAMBA native C++ port — BitwiseFactory implementation.
#include "BitwiseFactory.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "BitwiseList3Vars.h"
#include "Dnf.h"

namespace LSiMBA {
namespace MBA {

BitwiseFactory::BitwiseFactory(int vnumber,
                               const std::vector<std::string> *variables, bool noTable)
    : vnumber(vnumber), usesDefaultVars(variables == nullptr), noTable(noTable) {
  if (variables != nullptr) {
    this->variables = *variables;
    // The text puts the names in one after another (X[0] first): a name
    // holding a later X[j] gets renamed again.
    for (int i = 0; i < vnumber && i < int(this->variables.size()); ++i)
      for (int j = i + 1; j < vnumber; ++j)
        if (this->variables[i].find(getAltVname(j)) != std::string::npos)
          namesAsTokens = false;
  } else
    for (int i = 0; i < vnumber; ++i)
      this->variables.push_back(getAltVname(i));
}

std::string BitwiseFactory::getAltVname(int i) const {
  return "X[" + std::to_string(i) + "]";
}

void BitwiseFactory::initTable() {
  if (vnumber == 1)
    initTable1var();
  else if (vnumber == 2)
    initTable2vars();
  else if (vnumber == 3)
    initTable3vars();
}

void BitwiseFactory::initTable1var() {
  table = {"0", "X[0]"};
}

void BitwiseFactory::initTable2vars() {
  table = {"0",           "(X[0]&~X[1])", "(~X[0]&X[1])", "(X[0]^X[1])",
           "(X[0]&X[1])", "X[0]",         "X[1]",         "(X[0]|X[1])"};
}

void BitwiseFactory::initTable3vars() {
  table.assign(kBitwiseList3Vars, kBitwiseList3Vars + kBitwiseList3VarsCount);
}

std::string BitwiseFactory::createBitwiseImpl(const std::vector<int> &vector) {
  Dnf d(vnumber, vector);
  auto b = d.toBitwise();
  b->refine();
  std::string s = b->toString(variables);

  if (s.find('&') != std::string::npos || s.find('|') != std::string::npos ||
      s.find('^') != std::string::npos)
    s = "(" + s + ")";
  return s;
}

std::vector<int> BitwiseFactory::getBitwiseVector(const std::vector<int64_t> &vector,
                                                 int64_t offset) const {
  std::vector<int> out;
  for (int64_t v : vector)
    out.push_back(v == offset ? 0 : 1);
  return out;
}

int BitwiseFactory::getBitwiseIndexForVector(const std::vector<int64_t> &vector,
                                            int64_t offset) const {
  int index = 0;
  int add = 1;
  for (size_t i = 0; i + 1 < vector.size(); ++i) {
    if (vector[i + 1] != offset)
      index += add;
    add <<= 1;
  }
  return index;
}

std::string BitwiseFactory::getBitwiseFromTable(const std::vector<int64_t> &vector,
                                               int64_t offset) {
  if (!tableInit) {
    initTable();
    tableInit = true;
  }

  int index = getBitwiseIndexForVector(vector, offset);
  std::string bitwise = table[index];

  if (!usesDefaultVars) {
    for (int i = 0; i < vnumber; ++i) {
      std::string alt = getAltVname(i);
      size_t pos = 0;
      while ((pos = bitwise.find(alt, pos)) != std::string::npos) {
        bitwise.replace(pos, alt.size(), variables[i]);
        pos += variables[i].size();
      }
    }
  }

  return bitwise;
}

std::string BitwiseFactory::createBitwiseWithOffset(const std::vector<int64_t> &vector,
                                                  int64_t offset) {
  auto v = getBitwiseVector(vector, offset);
  return createBitwiseImpl(v);
}

std::string BitwiseFactory::createBitwiseUnnegated(const std::vector<int64_t> &vector,
                                                  int64_t offset) {
  if (!noTable && vnumber <= 3)
    return getBitwiseFromTable(vector, offset);
  return createBitwiseWithOffset(vector, offset);
}

namespace {
// The tables of 1, 2 and 3 variables as tokens (built once).
const std::vector<Tokens> &tokenTable(const std::vector<std::string> &table,
                                      int vnumber) {
  static const std::vector<Tokens> *tables[4] = {};
  static std::once_flag once[4];
  std::call_once(once[vnumber], [&] {
    auto *t = new std::vector<Tokens>(table.size());
    for (size_t i = 0; i < table.size(); ++i) {
      bool ok = lexTokens(table[i], (*t)[i]);
      (void)ok;
      assert(ok && "bitwise table entry not in the parser's notation");
    }
    tables[vnumber] = t;
  });
  return *tables[vnumber];
}
} // namespace

void BitwiseFactory::createBitwiseUnnegatedTokens(const std::vector<int64_t> &vector,
                                                  int64_t offset, Tokens &out) {
  if (!noTable && vnumber <= 3) {
    if (!namesAsTokens) {
      bool ok = lexTokens(getBitwiseFromTable(vector, offset), out);
      if (!ok) {
        out.clear();
        Token raw = Token::mkVar(getBitwiseFromTable(vector, offset));
        raw.kind = Token::Raw;
        out.push_back(raw);
      }
      return;
    }
    if (!tableInit) {
      initTable();
      tableInit = true;
    }
    if (tableTokens == nullptr)
      tableTokens = &tokenTable(table, vnumber);
    const Tokens &entry = (*tableTokens)[getBitwiseIndexForVector(vector, offset)];
    out = entry;
    if (!usesDefaultVars)
      for (Token &t : out)
        if (t.kind == Token::Var) {
          // "X[i]": the i-th name.
          int i = std::atoi(t.name.c_str() + 2);
          t.name = variables[i];
        }
    return;
  }
  Dnf d(vnumber, getBitwiseVector(vector, offset));
  auto b = d.toBitwise();
  b->refine();
  out.clear();
  b->toTokens(variables, out);
  for (const Token &t : out)
    if (t.kind == Token::Op && (t.op == '&' || t.op == '|' || t.op == '^')) {
      out.insert(out.begin(), Token::mkOp('('));
      out.push_back(Token::mkOp(')'));
      break;
    }
}

Tokens BitwiseFactory::createBitwiseTokens(std::vector<int64_t> vector, bool negated,
                                           int64_t offset) {
  std::vector<int64_t> origVector;
  bool origNegated = negated;
  if (textCheckEnabled())
    origVector = vector;
  if (!noTable && vnumber <= 3 && vector[0] != offset) {
    for (size_t i = 0; i < vector.size(); ++i)
      vector[i] = offset + (vector[i] - offset + 1) % 2;
    negated = true;
  }
  Tokens e;
  createBitwiseUnnegatedTokens(vector, offset, e);
  if (negated) {
    if (!e.empty() && e[0].kind == Token::Op && e[0].op == '~')
      e.erase(e.begin());
    else
      e.insert(e.begin(), Token::mkOp('~'));
  }
  if (textCheckEnabled()) {
    std::string s = renderTokens(e);
    if (s != createBitwise(origVector, origNegated, offset)) {
      fprintf(stderr, "SIMBA_TEXT_CHECK: createBitwiseTokens differs: %s\n", s.c_str());
      std::abort();
    }
  }
  return e;
}

std::string BitwiseFactory::createBitwise(std::vector<int64_t> vector, bool negated,
                                         int64_t offset) {
  if (!noTable && vnumber <= 3 && vector[0] != offset) {
    for (size_t i = 0; i < vector.size(); ++i)
      vector[i] = offset + (vector[i] - offset + 1) % 2;
    negated = true;
  }

  std::string e = createBitwiseUnnegated(vector, offset);
  if (negated)
    return e[0] == '~' ? e.substr(1) : "~" + e;
  return e;
}

} // namespace MBA
} // namespace LSiMBA
