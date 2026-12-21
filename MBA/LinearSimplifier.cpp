// GAMBA native C++ port — linear MBA simplifier implementation.
#include "LinearSimplifier.h"

#include <algorithm>
#include <set>

#include "Parser.h"
#include "TreeText.h"

namespace LSiMBA {
namespace MBA {

bool checkLinear(const std::string &expr, int bitCount) {
  auto tree = parse(expr, bitCount, false, false, false);
  if (tree == nullptr)
    return false;
  tree->refine();
  tree->markLinear();
  return tree->isLinear();
}

bool checkLinear(const Node &expr, int bitCount) {
  auto tree = reparse(expr, bitCount, false);
  if (tree == nullptr)
    return false;
  tree->refine();
  tree->markLinear();
  return tree->isLinear();
}

int countTerms(const std::string &expr) {
  int c = 0;
  for (char ch : expr)
    if (ch == '+' || ch == '-')
      c++;
  return c + (expr.empty() || expr[0] != '-' ? 1 : 0);
}

namespace {
bool isOpToken(const Token &t, char c) { return t.kind == Token::Op && t.op == c; }

// Calls f on each character of the text the tokens write that can be an
// operator ('*' twice for **; names and numbers have none, raw text may).
template <class F> void forEachOpChar(const Tokens &e, F f) {
  for (const Token &t : e) {
    if (t.kind == Token::Op) {
      if (t.op == 'P') {
        f('*');
        f('*');
      } else {
        f(t.op);
      }
    } else if (t.kind == Token::Raw) {
      for (char c : t.name)
        f(c);
    }
  }
}

// The tokens of std::to_string(v).
void appendNumber(Tokens &out, int64_t v) {
  if (v < 0) {
    out.push_back(Token::mkOp('-'));
    out.push_back(Token::mkNum(0 - static_cast<uint64_t>(v)));
  } else {
    out.push_back(Token::mkNum(static_cast<uint64_t>(v)));
  }
}

// expr[0] == '(' && expr.back() == ')': then expr.substr(1, size - 2).
void stripOuterParentheses(Tokens &e) {
  if (!e.empty() && tokensFront(e) == '(' && tokensBack(e) == ')') {
    if (e.front().kind == Token::Op && e.back().kind == Token::Op &&
        e.size() >= 2) {
      e.erase(e.begin());
      e.pop_back();
    } else {
      // Raw text at an end: cut the characters.
      std::string t = renderTokens(e);
      t = t.substr(1, t.size() - 2);
      if (!lexTokens(t, e)) {
        e.clear();
        Token raw = Token::mkVar(t);
        raw.kind = Token::Raw;
        e.push_back(raw);
      }
    }
  }
}

void append(Tokens &a, const Tokens &b) { a.insert(a.end(), b.begin(), b.end()); }

bool isSign(const Tokens &e, char c) { return e.size() == 1 && isOpToken(e[0], c); }

bool isZeroText(const Tokens &e) {
  return e.size() == 1 && e[0].kind == Token::Num && e[0].lo == 0 && e[0].hi == 0;
}
} // namespace

int countTerms(const Tokens &expr) {
  int c = 0;
  forEachOpChar(expr, [&](char ch) {
    if (ch == '+' || ch == '-')
      c++;
  });
  return c + (expr.empty() || tokensFront(expr) != '-' ? 1 : 0);
}

int computeBitwiseComplexity(const Node &root) {
  std::vector<NodeType> types = {NodeType::VARIABLE, NodeType::NEGATION};
  return root.countNodes(&types);
}

LinearSimplifier::LinearSimplifier(int bitCount, const std::string &expr, bool modRed,
                                   bool refine, int verifBitCount, Metric metric)
    : LinearSimplifier(bitCount, parse(expr, bitCount, modRed, false, false), modRed,
                       refine, verifBitCount, metric) {}

LinearSimplifier::LinearSimplifier(int bitCount, const Tokens &expr, bool modRed,
                                   bool refine, int verifBitCount, Metric metric)
    : LinearSimplifier(bitCount, parseTokens(expr, bitCount, modRed), modRed, refine,
                       verifBitCount, metric) {}

LinearSimplifier::LinearSimplifier(int bitCount, std::shared_ptr<Node> parsed,
                                   bool modRed, bool refine, int verifBitCount,
                                   Metric metric)
    : bitCount(bitCount),
      modulus(bitCount >= 64 ? ~0LL : (1LL << bitCount)),
      modRed(modRed), refine(refine),
      verifBitCount(verifBitCount), metric(metric), tree(std::move(parsed)) {
  init();
}

void LinearSimplifier::init() {
  valid = (tree != nullptr);

  if (valid) {
    collectAndEnumerateVariables();
    initGroupSizes();
    initResultVector();
  }
}

std::string LinearSimplifier::getTmpVname(int i) const {
  return "X[" + std::to_string(i) + "]";
}

int64_t LinearSimplifier::modRedInt(int64_t n) const {
  if (bitCount >= 64)
    return n;
  int64_t r = n % modulus;
  if (r < 0)
    r += modulus;
  return r;
}

int64_t LinearSimplifier::modInt(int64_t x) const {
  if (bitCount >= 64)
    return x;
  return x % modulus;
}

int64_t LinearSimplifier::prepareConstant(int64_t n) const {
  n = modRedInt(n);
  if (modRed)
    return n;
  if (bitCount >= 64)
    return n;
  if (n > modulus / 2)
    return n - modulus;
  return n;
}

void LinearSimplifier::collectAndEnumerateVariables() {
  variables.clear();
  tree->collectAndEnumerateVariables(variables);
  vnumber = static_cast<int>(variables.size());
  bitwiseFactory = std::make_shared<BitwiseFactory>(vnumber, &variables);
}

void LinearSimplifier::initGroupSizes() {
  for (int i = 1; i < vnumber; ++i)
    groupSizes.push_back(2 * groupSizes.back());
}

void LinearSimplifier::initResultVector() {
  resultVector.clear();
  for (int i = 0; i < (1 << vnumber); ++i) {
    int n = i;
    std::vector<uint64_t> par;
    for (int j = 0; j < vnumber; ++j) {
      par.push_back(n & 1);
      n >>= 1;
    }
    resultVector.push_back(static_cast<int64_t>(tree->eval(par)));
  }
}

int LinearSimplifier::computeBitwiseComplexityImpl(const Tokens &expr) const {
  auto node = parseTokens(expr, bitCount, modRed);
  if (node == nullptr)
    return 0;
  return computeBitwiseComplexity(*node);
}

int LinearSimplifier::computeAlternationLinear(const Tokens &expr) const {
  auto node = parseTokens(expr, bitCount, modRed);
  if (node == nullptr)
    return 0;
  return node->computeAlternationLinear();
}

int LinearSimplifier::computeMetric(const Tokens &e, Metric m, int t) const {
  if (m == Metric::ALTERNATION)
    return computeAlternationLinear(e);
  if (m == Metric::TERMS)
    return t != -1 ? t : countTerms(e);
  if (m == Metric::STRING)
    return static_cast<int>(tokensLength(e));
  return computeBitwiseComplexityImpl(e);
}

void LinearSimplifier::checkSolutionComplexity(const Tokens &e, int t,
                                              int64_t constant) {
  Tokens expr = e;
  if (constant != -1) {
    expr = addConstant(e, constant);
    if (t != -1)
      t += 1;
  }

  if (res.empty()) {
    res = expr;
    complVec.assign(static_cast<int>(Metric::COUNT) - static_cast<int>(metric), -1);
    if (t != -1 && metric <= Metric::TERMS)
      complVec[static_cast<int>(Metric::TERMS) - static_cast<int>(metric)] = t;
    return;
  }

  std::vector<int> newCompl(static_cast<int>(Metric::COUNT) - static_cast<int>(metric),
                            -1);
  for (int m = 0; m < static_cast<int>(Metric::COUNT) - static_cast<int>(metric); ++m) {
    Metric mm = static_cast<Metric>(static_cast<int>(metric) + m);
    newCompl[m] = computeMetric(expr, mm, t);
    if (complVec[m] == -1)
      complVec[m] = computeMetric(res, mm);

    if (newCompl[m] > complVec[m])
      return;
    if (newCompl[m] < complVec[m]) {
      res = expr;
      complVec = newCompl;
      return;
    }
  }
}

int LinearSimplifier::getTermCountOfCurrentSolution() const {
  int m = static_cast<int>(Metric::TERMS) - static_cast<int>(metric);
  return complVec[m];
}

Tokens LinearSimplifier::getBitwiseExpression(int offset) {
  return bitwiseFactory->createBitwiseTokens(resultVector, false, offset);
}

Tokens LinearSimplifier::getBitwiseForVector(const std::vector<int64_t> &vector, int64_t offset) {
  return bitwiseFactory->createBitwiseTokens(vector, false, offset);
}

Tokens LinearSimplifier::getNegatedBitwiseForVector(const std::vector<int64_t> &vector) {
  return bitwiseFactory->createBitwiseTokens(vector, true);
}

bool LinearSimplifier::isSumModulo(int64_t s1, int64_t s2, int64_t a) const {
  if (bitCount >= 64)
    return s1 + s2 == a;
  return s1 + s2 == a || s1 + s2 == a + modulus;
}

bool LinearSimplifier::isDoubleModulo(int64_t a, int64_t b) const {
  if (bitCount >= 64)
    return 2 * b == a;
  return 2 * b == a || 2 * b == a + modulus;
}

Tokens LinearSimplifier::term(const Tokens &bitwise, int64_t coeff, bool first) {
  int64_t c = prepareConstant(coeff);
  Tokens termToks;

  if (!first || c < 0) {
    termToks.push_back(Token::mkOp(c >= 0 ? '+' : '-'));
    if (c < 0)
      c = static_cast<int64_t>(0 - static_cast<uint64_t>(c));
  }

  if (c != 1) {
    appendNumber(termToks, c);
    termToks.push_back(Token::mkOp('*'));
  }
  append(termToks, bitwise);

  return termToks;
}

Tokens LinearSimplifier::compose(const std::vector<Tokens> &bitwises,
                                 const std::vector<int64_t> &coeffs) {
  Tokens simpl;
  for (size_t i = 0; i < bitwises.size(); ++i)
    append(simpl, term(bitwises[i], coeffs[i], i == 0));
  return simpl;
}

Tokens LinearSimplifier::termRefinement(int64_t r1, bool first, int64_t rAlt) {
  std::vector<int64_t> t;
  for (int64_t r2 : resultVector)
    t.push_back(r2 == r1 || (rAlt != -1 && r2 == rAlt) ? 1 : 0);

  Tokens bitwise = getBitwiseForVector(t);
  return term(bitwise, r1, first);
}

Tokens LinearSimplifier::expressionForEachUniqueValue(
    const std::vector<int64_t> &resultSet) {
  Tokens expr;
  bool first = true;
  for (int64_t r : resultSet) {
    if (r != 0) {
      append(expr, termRefinement(r, first));
      first = false;
    }
  }

  if (resultSet.size() == 1)
    stripOuterParentheses(expr);

  return expr;
}

void LinearSimplifier::tryFindNegatedSingleExpression(
    const std::vector<int64_t> &resultSet) {
  std::vector<int64_t> s = resultSet;
  int64_t a = s.back();
  s.pop_back();
  int64_t b = s.back();
  s.pop_back();

  bool aDouble = isDoubleModulo(a, b);
  bool bDouble = isDoubleModulo(b, a);
  if (!aDouble && !bDouble)
    return;

  if (aDouble)
    std::swap(a, b);

  if (resultVector[0] == b)
    return;

  std::vector<int64_t> t;
  for (int64_t r : resultVector)
    t.push_back(r == b ? 1 : 0);
  Tokens e = getNegatedBitwiseForVector(t);

  e = term(e, -a, true);
  stripOuterParentheses(e);

  checkSolutionComplexity(e, 1);
}

void LinearSimplifier::tryEliminateUniqueValue(const std::vector<int64_t> &uniqueValues,
                                              int64_t constant) {
  int l = static_cast<int>(uniqueValues.size());
  if (l > 4)
    return;

  for (int i = 0; i < l - 1; ++i) {
    for (int j = i + 1; j < l; ++j) {
      for (int k = 0; k < l; ++k) {
        if (k == i || k == j)
          continue;

        if (isSumModulo(uniqueValues[i], uniqueValues[j], uniqueValues[k])) {
          Tokens simpler;
          for (int i1 : {i, j})
            append(simpler, termRefinement(uniqueValues[i1], i1 == i, uniqueValues[k]));

          if (l > 3) {
            std::set<int64_t> resultSet(uniqueValues.begin(), uniqueValues.end());
            resultSet.erase(uniqueValues[i]);
            resultSet.erase(uniqueValues[j]);
            resultSet.erase(uniqueValues[k]);

            while (!resultSet.empty()) {
              int64_t r1 = *resultSet.begin();
              resultSet.erase(resultSet.begin());
              append(simpler, termRefinement(r1, false));
            }
          }

          checkSolutionComplexity(simpler, l - 1, constant);
          return;
        }
      }
    }
  }

  if (l < 4)
    return;

  int64_t sum = 0;
  for (int64_t v : uniqueValues)
    sum += v;
  for (int i = 0; i < l; ++i) {
    if (2 * uniqueValues[i] != sum)
      continue;

    Tokens simpler;
    bool first = true;
    for (int j = 0; j < l; ++j) {
      if (i == j)
        continue;
      append(simpler, termRefinement(uniqueValues[j], first, uniqueValues[i]));
      first = false;
    }

    checkSolutionComplexity(simpler, l - 1, constant);
    return;
  }
}

int64_t LinearSimplifier::reduceByConstant() {
  int64_t constant = resultVector[0];
  if (constant != 0) {
    for (size_t i = 0; i < resultVector.size(); ++i) {
      resultVector[i] -= constant;
      resultVector[i] = static_cast<int64_t>(modRedInt(resultVector[i]));
    }
  }
  return constant;
}

void LinearSimplifier::findTwoExpressionsByTwoValues() {
  std::set<int64_t> resultSet(resultVector.begin(), resultVector.end());
  resultSet.erase(0);

  int64_t a = *resultSet.begin();
  resultSet.erase(resultSet.begin());
  int64_t b = *resultSet.begin();

  determineCombOfTwo(a, b);
  determineCombOfTwo(modRedInt(a - b), b);
  determineCombOfTwo(a, modRedInt(b - a));
}

std::vector<std::vector<Decision>> LinearSimplifier::getDecisionVector(
    int64_t coeff1, int64_t coeff2, const std::vector<int64_t> *vec) const {
  const std::vector<int64_t> &v = (vec != nullptr) ? *vec : resultVector;
  std::vector<std::vector<Decision>> d;

  for (int64_t r : v) {
    std::vector<Decision> e;
    bool f = modInt(r - coeff1) == 0;
    bool s = modInt(r - coeff2) == 0;
    bool b = modInt(r - coeff1 - coeff2) == 0;
    if (r == 0 && vnumber > 4)
      b = false;
    if (f && s && vnumber > 4)
      s = false;

    if (modInt(r) == 0)
      e.push_back(Decision::NONE);
    if (b)
      e.push_back(Decision::BOTH);
    if (f)
      e.push_back(Decision::FIRST);
    if (s)
      e.push_back(Decision::SECOND);

    d.push_back(e);
  }

  return d;
}

bool LinearSimplifier::mustSplit(const std::vector<std::vector<Decision>> &d) const {
  for (const auto &e : d)
    if (e.size() > 1)
      return true;
  return false;
}

std::vector<std::vector<std::vector<Decision>>> LinearSimplifier::split(
    std::vector<std::vector<Decision>> d) {
  std::vector<std::vector<Decision>> sec;
  bool splitFlag = false;

  for (auto &e : d) {
    if (splitFlag) {
      sec.push_back(e);
      continue;
    }
    if (e.size() > 1) {
      splitFlag = true;
      sec.push_back({e.back()});
      e.pop_back();
      continue;
    }
    sec.push_back(e);
  }

  return {d, sec};
}

void LinearSimplifier::determineCombOfTwoForCase(
    int64_t coeff1, int64_t coeff2, const std::vector<std::vector<Decision>> &caseVec,
    bool secNegated) {
  std::vector<int64_t> l1;
  for (const auto &c : caseVec)
    l1.push_back(c == std::vector<Decision>{Decision::FIRST} ||
                       c == std::vector<Decision>{Decision::BOTH}
                     ? 1
                     : 0);
  Tokens first = getBitwiseForVector(l1);

  std::vector<int64_t> l2;
  for (const auto &c : caseVec)
    l2.push_back(c == std::vector<Decision>{Decision::SECOND} ||
                       c == std::vector<Decision>{Decision::BOTH}
                     ? 1
                     : 0);
  Tokens second =
      secNegated ? getNegatedBitwiseForVector(l2) : getBitwiseForVector(l2);

  Tokens e = compose({first, second},
                          {coeff1, secNegated ? -coeff2 : coeff2});
  checkSolutionComplexity(e, 2);
}

void LinearSimplifier::determineCombOfTwo(int64_t coeff1, int64_t coeff2,
                                          const std::vector<int64_t> *vec, bool secNegated) {
  auto d = getDecisionVector(coeff1, coeff2, vec);
  std::vector<std::vector<std::vector<Decision>>> cases = {d};

  while (!cases.empty()) {
    auto caseVec = cases.back();
    cases.pop_back();
    if (mustSplit(caseVec)) {
      auto splitRes = split(caseVec);
      for (auto &s : splitRes)
        cases.push_back(s);
      continue;
    }

    determineCombOfTwoForCase(coeff1, coeff2, caseVec, secNegated);
  }
}

void LinearSimplifier::tryFindNegatedAndUnnegatedExpression() {
  std::set<int64_t> unique(resultVector.begin(), resultVector.end());
  if (unique.size() != 3 && unique.size() != 4)
    return;

  int64_t negCoeff = resultVector[0];
  std::vector<int64_t> vec;
  for (int64_t a : resultVector)
    vec.push_back(static_cast<int64_t>(modRedInt(a - negCoeff)));

  std::vector<int64_t> uniqueValues;
  for (int64_t r : std::set<int64_t>(vec.begin(), vec.end()))
    if (r != 0 && r != negCoeff)
      uniqueValues.push_back(r);

  if (uniqueValues.size() > 2)
    return;

  if (uniqueValues.size() == 2) {
    int64_t a = uniqueValues[0];
    int64_t b = uniqueValues[1];

    if (modInt(b - a - negCoeff) != 0) {
      std::swap(a, b);
      if (modInt(b - a - negCoeff) != 0)
        return;
    }

    int64_t unnegCoeff = a;
    determineCombOfTwo(unnegCoeff, negCoeff, &vec, true);
    return;
  }

  int64_t a = uniqueValues[0];
  determineCombOfTwo(a, negCoeff, &vec, true);
  determineCombOfTwo(modRedInt(a - negCoeff), negCoeff, &vec, true);
}

void LinearSimplifier::tryFindTwoNegatedExpressions() {
  std::set<int64_t> unique(resultVector.begin(), resultVector.end());
  if (unique.size() != 3 && unique.size() != 4)
    return;

  int64_t coeffSum = resultVector[0];
  std::vector<int64_t> vec;
  for (int64_t a : resultVector)
    vec.push_back(static_cast<int64_t>(modRedInt(a - coeffSum)));

  std::vector<int64_t> uniqueValues;
  for (int64_t r : std::set<int64_t>(vec.begin(), vec.end()))
    if (r != 0 && r != coeffSum)
      uniqueValues.push_back(r);

  if (uniqueValues.size() > 2)
    return;
  if (uniqueValues.size() == 1)
    return;

  int64_t a = uniqueValues[0];
  int64_t b = uniqueValues[1];

  if (modInt(b + a - coeffSum) != 0)
    return;

  int64_t coeff1 = a;
  std::vector<int64_t> l;
  for (int64_t r : vec)
    l.push_back(r == coeff1 || r == coeffSum ? 1 : 0);
  Tokens bitwise1 = getNegatedBitwiseForVector(l);

  int64_t coeff2 = b;
  for (size_t i = 0; i < vec.size(); ++i)
    vec[i] = static_cast<int64_t>(modRedInt(vec[i] - coeff1 * l[i]));
  std::vector<int64_t> vec2;
  for (int64_t r : vec)
    vec2.push_back(r == coeff2 ? 1 : 0);
  Tokens bitwise2 = getNegatedBitwiseForVector(vec2);

  Tokens e = compose({bitwise1, bitwise2}, {-coeff1, -coeff2});
  checkSolutionComplexity(e, 2);
}

Tokens LinearSimplifier::addConstant(const Tokens &expr, int64_t constant) {
  if (constant == 0)
    return expr;

  Tokens e;
  bool wrap = isBitwiseWithBinop(expr);
  int64_t c = prepareConstant(constant);
  appendNumber(e, c);
  if (!expr.empty() && (wrap || tokensFront(expr) != '-'))
    e.push_back(Token::mkOp('+'));
  if (wrap)
    e.push_back(Token::mkOp('('));
  append(e, expr);
  if (wrap)
    e.push_back(Token::mkOp(')'));

  return e;
}

void LinearSimplifier::tryRefineSingleTerm(const std::vector<int64_t> &resultSet) {
  int l = static_cast<int>(resultSet.size());
  if (l > 2)
    return;

  if (resultVector[0] == 0) {
    Tokens e = expressionForEachUniqueValue(resultSet);
    stripOuterParentheses(e);
    checkSolutionComplexity(e, 1);
  }

  tryFindNegatedSingleExpression(resultSet);
}

void LinearSimplifier::tryRefineTwoTermsFirstZero(const std::vector<int64_t> &resultSet) {
  int l = static_cast<int>(resultSet.size());

  if (l == 3) {
    findTwoExpressionsByTwoValues();
  } else if (l == 4) {
    std::vector<int64_t> uniqueValues;
    for (int64_t r : std::set<int64_t>(resultVector.begin(), resultVector.end()))
      if (r != 0)
        uniqueValues.push_back(r);
    tryEliminateUniqueValue(uniqueValues);
  }
}

void LinearSimplifier::tryRefineTwoTermsFirstNonZero(
    const std::vector<int64_t> &resultSet) {
  int l = static_cast<int>(resultSet.size());

  std::vector<int64_t> resultVectorCopy = resultVector;

  if (l == 2) {
    int64_t constant = reduceByConstant();
    Tokens e = expressionForEachUniqueValue(
        std::vector<int64_t>(resultVector.begin(), resultVector.end()));
    e = addConstant(e, constant);
    checkSolutionComplexity(e, 2);

    resultVector = resultVectorCopy;
  }

  if (l <= 4) {
    tryFindNegatedAndUnnegatedExpression();
    tryFindTwoNegatedExpressions();
  }
}

void LinearSimplifier::tryRefineTwoTerms(const std::vector<int64_t> &resultSet) {
  if (resultVector[0] == 0)
    tryRefineTwoTermsFirstZero(resultSet);
  else
    tryRefineTwoTermsFirstNonZero(resultSet);
}

bool LinearSimplifier::checkTermCount(int value) const {
  if (lincombTerms <= value)
    return true;
  if (metric != Metric::TERMS)
    return false;
  return getTermCountOfCurrentSolution() <= value;
}

void LinearSimplifier::tryRefine() {
  initResultVector();

  if (checkTermCount(1))
    return;

  std::set<int64_t> resultSet(resultVector.begin(), resultVector.end());
  std::vector<int64_t> resultSetVec(resultSet.begin(), resultSet.end());

  tryRefineSingleTerm(resultSetVec);

  if (checkTermCount(2))
    return;

  tryRefineTwoTerms(resultSetVec);

  if (checkTermCount(3))
    return;

  int64_t constant = reduceByConstant();
  std::vector<int64_t> uniqueValues;
  for (int64_t r : std::set<int64_t>(resultVector.begin(), resultVector.end()))
    if (r != 0)
      uniqueValues.push_back(r);
  tryEliminateUniqueValue(uniqueValues, constant);

  int c = static_cast<int>(uniqueValues.size()) + (constant != 0 ? 1 : 0);
  if (checkTermCount(c))
    return;

  Tokens simpler = expressionForEachUniqueValue(uniqueValues);
  simpler = addConstant(simpler, constant);
  checkSolutionComplexity(simpler, c);
}

void LinearSimplifier::simplifyOneValue(const std::vector<int64_t> &resultSet) {
  std::set<int64_t> s(resultSet.begin(), resultSet.end());
  int64_t coefficient = *s.begin();
  Tokens e;
  appendNumber(e, prepareConstant(coefficient));
  checkSolutionComplexity(e, 1);
}

std::vector<std::vector<int>> LinearSimplifier::getVariableCombinations() const {
  std::vector<std::vector<int>> comb;
  for (int v = 0; v < vnumber; ++v)
    comb.push_back({v});
  int newCount = vnumber;

  for (int count = 1; count < vnumber; ++count) {
    int size = static_cast<int>(comb.size());
    int nnew = 0;
    for (int i = size - newCount; i < size; ++i) {
      for (int v = comb[i].back() + 1; v < vnumber; ++v) {
        auto e = comb[i];
        e.push_back(v);
        comb.push_back(e);
        nnew++;
      }
    }
    newCount = nnew;
  }

  return comb;
}

Tokens LinearSimplifier::conjunction(int64_t coeff, const std::vector<int> &vars,
                                     bool first) {
  if (coeff == 0)
    return {};

  Tokens conj;
  if (vars.size() > 1)
    conj.push_back(Token::mkOp('('));

  for (size_t i = 0; i < vars.size(); ++i) {
    if (i > 0)
      conj.push_back(Token::mkOp('&'));
    conj.push_back(Token::mkVar(variables[vars[i]]));
  }

  if (vars.size() > 1)
    conj.push_back(Token::mkOp(')'));
  return term(conj, coeff, first);
}

bool LinearSimplifier::areVariablesTrue(int n, const std::vector<int> &variables) const {
  int prev = 0;
  for (int v : variables) {
    n >>= (v - prev);
    prev = v;
    if ((n & 1) == 0)
      return false;
  }
  return true;
}

void LinearSimplifier::subtractCoefficient(int64_t coeff, int firstStart,
                                          const std::vector<int> &variables) {
  int groupsize1 = groupSizes[variables[0]];
  int period1 = 2 * groupsize1;
  for (int start = firstStart; start < static_cast<int>(resultVector.size());
       start += period1) {
    for (int i = start; i < start + groupsize1; ++i) {
      if (i != firstStart &&
          (variables.size() == 1 || areVariablesTrue(i, {variables.begin() + 1,
                                                         variables.end()}))) {
        resultVector[i] -= coeff;
      }
    }
  }
}

void LinearSimplifier::simplifyGeneric() {
  int l = static_cast<int>(resultVector.size());
  Tokens expr;
  int termCount = 0;

  int64_t constant = prepareConstant(resultVector[0]);
  for (int i = 1; i < l; ++i)
    resultVector[i] -= constant;

  bool first = true;
  if (constant != 0) {
    appendNumber(expr, constant);
    termCount += 1;
    first = false;
  }

  auto combinations = getVariableCombinations();
  for (const auto &comb : combinations) {
    int index = 0;
    for (int v : comb)
      index += groupSizes[v];
    int64_t coeff = prepareConstant(resultVector[index]);

    if (coeff == 0)
      continue;

    subtractCoefficient(coeff, index, comb);
    append(expr, conjunction(coeff, comb, first));
    termCount += 1;
    first = false;
  }

  if (expr.empty())
    expr.push_back(Token::mkNum(0));
  else if (termCount == 1)
    stripOuterParentheses(expr);

  checkSolutionComplexity(expr, termCount);
  lincombTerms = termCount;
}

bool LinearSimplifier::trySimplifyFewerVariables() {
  std::vector<std::string> occuring;
  auto t = parseTokens(res, bitCount, modRed);
  if (t == nullptr)
    return false;
  t->collectAndEnumerateVariables(occuring);

  int vnumber = static_cast<int>(occuring.size());
  if (vnumber > 3)
    return false;

  std::vector<std::string> tmpVars;
  for (int i = 0; i < vnumber; ++i)
    tmpVars.push_back(getTmpVname(i));

  // The tree with the temporary names, as parsed from its text.
  LinearSimplifier innerSimplifier(bitCount, reparse(*t, bitCount, modRed, &tmpVars),
                                   modRed, refine, verifBitCount, metric);
  Tokens inner = innerSimplifier.simplifyImpl(false);

  t = parseTokens(inner, bitCount, modRed);
  t->enumerateVariables(tmpVars);
  Tokens expr;
  treeTokens(*t, expr, &occuring);

  checkSolutionComplexity(expr);
  return true;
}

Tokens LinearSimplifier::simplifyImpl(bool useZ3, bool alreadySplit) {
  if (vnumber > 3) {
    if (alreadySplit) {
      std::set<int64_t> resultSet(resultVector.begin(), resultVector.end());
      if (refine && resultSet.size() == 1)
        simplifyOneValue(std::vector<int64_t>(resultSet.begin(), resultSet.end()));
      else {
        simplifyGeneric();
        if (refine)
          tryRefine();
      }
    } else {
      simplifyGeneric();
      if (!trySimplifyFewerVariables())
        trySplit();
    }
  } else {
    std::set<int64_t> resultSet(resultVector.begin(), resultVector.end());
    if (refine && resultSet.size() == 1)
      simplifyOneValue(std::vector<int64_t>(resultSet.begin(), resultSet.end()));
    else {
      simplifyGeneric();
      if (refine)
        tryRefine();
    }
  }

  return res;
}

bool LinearSimplifier::isInputLinear() {
  tree->refine();
  tree->markLinear();
  return tree->isLinear();
}

bool LinearSimplifier::checkVerify(const Tokens &simpl) {
  if (verifBitCount == -1)
    return true;
  return isInputLinear();
}

bool LinearSimplifier::simplifyTokens(bool useZ3, Tokens &out) {
  res.clear();
  complVec.clear();

  Tokens simpl = simplifyImpl(useZ3);
  if (!checkVerify(simpl)) {
    out.clear();
    return false;
  }
  out = std::move(simpl);
  return true;
}

std::string LinearSimplifier::simplify(bool useZ3) {
  Tokens out;
  return simplifyTokens(useZ3, out) ? renderTokens(out) : "";
}

// ---- helpers used by trySplit / simplifyPartsAndCompose ----

std::vector<Tokens> LinearSimplifier::splitIntoTerms(const Tokens &expr) const {
  // (res here is a candidate built from tokens, never raw text.)
  std::vector<Tokens> l;
  Tokens cur;
  for (const Token &t : expr) {
    if (isOpToken(t, '+') || isOpToken(t, '-')) {
      if (!cur.empty()) {
        l.push_back(cur);
        cur.clear();
      }
      l.push_back(Tokens{t});
    } else {
      cur.push_back(t);
    }
  }
  if (!cur.empty())
    l.push_back(cur);

  if (!l.empty() && isSign(l[0], '+'))
    l.erase(l.begin());
  if (l.empty() || !isSign(l[0], '-'))
    l.insert(l.begin(), Tokens{Token::mkOp('+')});

  return l;
}

std::vector<std::set<std::string>> LinearSimplifier::findVariablesInTerms(
    const std::vector<Tokens> &l) const {
  std::vector<std::set<std::string>> v;
  for (const auto &e : l) {
    v.push_back({});
    if (isSign(e, '+') || isSign(e, '-'))
      continue;

    auto node = parseTokens(e, bitCount, modRed);
    if (node != nullptr) {
      std::vector<std::string> vars;
      node->collectAndEnumerateVariables(vars);
      v.back() = std::set<std::string>(vars.begin(), vars.end());
    }
  }
  return v;
}

std::tuple<int, std::vector<int>, std::vector<int>, std::vector<int>, std::vector<int>>
LinearSimplifier::partitionTermsWrtVariableCount(
    const std::vector<Tokens> &l,
    const std::vector<std::set<std::string>> &v) const {
  int constIdx = -1;
  std::vector<int> l1, l2, l3, lrem;

  for (size_t i = 0; i < v.size(); ++i) {
    int lv = static_cast<int>(v[i].size());
    if (lv == 0) {
      if (!isSign(l[i], '+') && !isSign(l[i], '-'))
        constIdx = static_cast<int>(i);
      continue;
    } else if (lv == 1) {
      l1.push_back(static_cast<int>(i));
    } else if (lv == 2) {
      l2.push_back(static_cast<int>(i));
    } else if (lv == 3) {
      l3.push_back(static_cast<int>(i));
    } else {
      lrem.push_back(static_cast<int>(i));
    }
  }

  return {constIdx, l1, l2, l3, lrem};
}

bool LinearSimplifier::tryFindMatchingPartition(
    int i, const std::set<std::string> &variables,
    std::vector<std::set<std::string>> &partitionV,
    std::vector<std::vector<int>> &partitionT) const {
  for (size_t j = 0; j < partitionV.size(); ++j) {
    std::set<std::string> diff = variables;
    for (const auto &x : partitionV[j])
      diff.erase(x);
    if (diff.empty()) {
      partitionT[j].push_back(i);
      return true;
    }
  }
  return false;
}

std::pair<std::vector<int>, bool> LinearSimplifier::determineIntersections(
    const std::set<std::string> &variables,
    const std::vector<std::set<std::string>> &partitionV) const {
  std::vector<int> intersections;
  bool valid = true;

  for (size_t j = 0; j < partitionV.size(); ++j) {
    const auto &part = partitionV[j];

    std::set<std::string> inter;
    for (const auto &x : variables)
      if (part.count(x))
        inter.insert(x);
    if (inter.empty())
      continue;

    intersections.push_back(static_cast<int>(j));

    if (valid) {
      std::set<std::string> uni = variables;
      for (const auto &x : part)
        uni.insert(x);
      if (intersections.size() > 0 || uni.size() > 3)
        valid = false;
    }
  }

  return {intersections, valid};
}

std::vector<std::vector<int>> LinearSimplifier::partition(
    const std::vector<std::set<std::string>> &v, const std::vector<int> &l1,
    const std::vector<int> &l2, const std::vector<int> &l3,
    std::vector<int> &lrem) {
  std::vector<std::set<std::string>> partitionV;
  std::vector<std::vector<int>> partitionT;
  std::set<std::string> remV;

  for (int i : lrem)
    for (const auto &x : v[i])
      remV.insert(x);

  std::vector<int> l23 = l2;
  for (int x : l3)
    l23.push_back(x);

  for (int i : l23) {
    std::set<std::string> inter;
    for (const auto &x : v[i])
      if (remV.count(x))
        inter.insert(x);
    if (!inter.empty()) {
      for (const auto &x : v[i])
        remV.insert(x);
      lrem.push_back(i);
      continue;
    }

    if (tryFindMatchingPartition(i, v[i], partitionV, partitionT))
      continue;

    auto interRes = determineIntersections(v[i], partitionV);
    const auto &intersections = interRes.first;

    if (intersections.empty()) {
      partitionV.push_back(v[i]);
      partitionT.push_back({i});
    } else if (intersections.size() == 1) {
      partitionV[intersections[0]] =
          partitionV[intersections[0]];
      for (const auto &x : v[i])
        partitionV[intersections[0]].insert(x);
      partitionT[intersections[0]].push_back(i);
    } else {
      for (const auto &x : v[i])
        remV.insert(x);
      lrem.push_back(i);

      for (auto it = intersections.rbegin(); it != intersections.rend(); ++it) {
        int j = *it;
        for (const auto &x : partitionV[j])
          remV.insert(x);
        for (int x : partitionT[j])
          lrem.push_back(x);

        partitionV.erase(partitionV.begin() + j);
        partitionT.erase(partitionT.begin() + j);
      }
    }
  }

  for (int i : l1) {
    std::set<std::string> vi = v[i];
    std::string var = *vi.begin();

    if (remV.count(var)) {
      lrem.push_back(i);
      continue;
    }

    bool done = false;
    for (size_t j = 0; j < partitionV.size(); ++j) {
      if (partitionV[j].count(var)) {
        partitionT[j].push_back(i);
        done = true;
        break;
      }
    }

    if (!done) {
      partitionV.push_back({var});
      partitionT.push_back({i});
    }
  }

  return partitionT;
}

Tokens LinearSimplifier::composeTerms(const std::vector<Tokens> &l,
                                     const std::vector<int> &indices,
                                     bool leadingSign) const {
  Tokens e;
  for (int i : indices) {
    append(e, l[i - 1]);
    append(e, l[i]);
  }

  // (e starts with a sign token: dropping it is e.substr(1).)
  if (!leadingSign && !(!e.empty() && tokensFront(e) == '-'))
    e.erase(e.begin());
  return e;
}

bool LinearSimplifier::isBitwiseWithBinop(const Tokens &expr) const {
  bool hasArith = false, hasBitw = false;
  forEachOpChar(expr, [&](char ch) {
    if (ch == '+' || ch == '*' || ch == '-')
      hasArith = true;
    if (ch == '&' || ch == '|' || ch == '^')
      hasBitw = true;
  });
  return !hasArith && hasBitw;
}

namespace {
// simpl += (simpl empty or s starts with '-' ? "" : "+") + s, with s in
// parentheses when it is bitwise with a binary operator.
void appendPart(Tokens &simpl, const Tokens &s, bool wrap) {
  if (!simpl.empty() && (wrap || tokensFront(s) != '-'))
    simpl.push_back(Token::mkOp('+'));
  if (wrap)
    simpl.push_back(Token::mkOp('('));
  append(simpl, s);
  if (wrap)
    simpl.push_back(Token::mkOp(')'));
}
} // namespace

Tokens LinearSimplifier::simplifyPartsAndCompose(
    const std::vector<Tokens> &l, const std::vector<std::vector<int>> &partition,
    int constIdx, const std::vector<int> &lrem) {
  Tokens simpl;

  for (const auto &part : partition) {
    Tokens e = composeTerms(l, part, false);

    LinearSimplifier innerSimplifier(bitCount, e, modRed, refine, verifBitCount, metric);
    Tokens s = innerSimplifier.simplifyImpl(false, true);

    if (constIdx != -1) {
      append(e, l[constIdx - 1]);
      append(e, l[constIdx]);

      LinearSimplifier innerSimplifier2(bitCount, e, modRed, refine, verifBitCount,
                                        metric);
      Tokens s2 = innerSimplifier2.simplifyImpl(false, true);

      if (countTerms(s) == countTerms(s2)) {
        s = s2;
        constIdx = -1;
      }
    }

    if (s.empty() || isZeroText(s))
      continue;

    appendPart(simpl, s, isBitwiseWithBinop(s));
  }

  if (lrem.empty()) {
    if (constIdx != -1) {
      append(simpl, l[constIdx - 1]);
      append(simpl, l[constIdx]);
    }

    if (simpl.empty())
      simpl.push_back(Token::mkNum(0));
    return simpl;
  }

  Tokens e = composeTerms(l, lrem, false);
  if (constIdx != -1) {
    append(e, l[constIdx - 1]);
    append(e, l[constIdx]);
  }

  if (!e.empty()) {
    LinearSimplifier innerSimplifier(bitCount, e, modRed, refine, verifBitCount, metric);
    Tokens s = innerSimplifier.simplifyImpl(false, true);

    if (!s.empty() && !isZeroText(s))
      appendPart(simpl, s, isBitwiseWithBinop(s));
  }

  if (simpl.empty())
    simpl.push_back(Token::mkNum(0));
  return simpl;
}

void LinearSimplifier::trySplit() {
  auto l = splitIntoTerms(res);
  auto v = findVariablesInTerms(l);
  auto part = partitionTermsWrtVariableCount(l, v);
  int constIdx = std::get<0>(part);
  auto l1 = std::get<1>(part);
  auto l2 = std::get<2>(part);
  auto l3 = std::get<3>(part);
  auto lrem = std::get<4>(part);

  auto partitionRes = partition(v, l1, l2, l3, lrem);

  Tokens e = simplifyPartsAndCompose(l, partitionRes, constIdx, lrem);
  checkSolutionComplexity(e);
}

std::string simplifyLinearMba(const std::string &expr, int bitCount, bool useZ3,
                              bool checkLinearFlag, bool modRed, bool refine,
                              int verifBitCount, Metric metric) {
  if (checkLinearFlag && !checkLinear(expr, bitCount))
    return "";

  LinearSimplifier simplifier(bitCount, expr, modRed, refine, verifBitCount, metric);
  if (!simplifier.valid)
    return "";

  return simplifier.simplify(useZ3);
}

} // namespace MBA
} // namespace LSiMBA
