#include "MBAChecker.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "MBA/TreeText.h"

using LSiMBA::ExpressionType;

namespace {

using LSiMBA::MBA::PrintedToken;

// MBAChecker's grammar over the tokens Node::toString would write: the same
// productions and the same verdicts, with a variable or a number one token
// instead of a run of characters.
class TokenChecker {
public:
  explicit TokenChecker(const std::vector<PrintedToken> &toks) : toks(toks) {}

  bool check() {
    ExpressionType t;
    if (!inclusiveDisjunction(t))
      return false;
    return pos == toks.size();
  }

private:
  const std::vector<PrintedToken> &toks;
  size_t pos = 0;

  bool isOp(char c, size_t at) const {
    return at < toks.size() && toks[at].kind == PrintedToken::Op &&
           toks[at].op == c;
  }
  bool isOp(char c) const { return isOp(c, pos); }
  bool isKind(PrintedToken::Kind k) const {
    return pos < toks.size() && toks[pos].kind == k;
  }

  bool chain(char c, ExpressionType &t, bool (TokenChecker::*sub)(ExpressionType &)) {
    if (!(this->*sub)(t))
      return false;
    if (t == ExpressionType::mixed && isOp(c))
      return false;
    while (isOp(c)) {
      ++pos;
      ExpressionType u;
      if (!(this->*sub)(u) || u != t)
        return false;
    }
    return true;
  }
  bool inclusiveDisjunction(ExpressionType &t) {
    return chain('|', t, &TokenChecker::exclusiveDisjunction);
  }
  bool exclusiveDisjunction(ExpressionType &t) {
    return chain('^', t, &TokenChecker::conjunction);
  }
  bool conjunction(ExpressionType &t) {
    return chain('&', t, &TokenChecker::sum);
  }

  bool sum(ExpressionType &t) {
    if (!product(t))
      return false;
    while (isOp('+') || isOp('-')) {
      ++pos;
      ExpressionType u;
      if (!product(u))
        return false;
      if (t == ExpressionType::bitwise ||
          (t != ExpressionType::mixed && u != t))
        t = ExpressionType::mixed;
    }
    return true;
  }

  bool product(ExpressionType &t) {
    if (!factor(t))
      return false;
    int bitwiseCount = (t != ExpressionType::arithmetic);
    // A '*' of "**" here is read as a product whose factor starts with the
    // second '*', which fails.
    while (isOp('*') || isOp('P')) {
      if (isOp('P'))
        return false;
      ++pos;
      ExpressionType u;
      if (!factor(u))
        return false;
      if (u != ExpressionType::arithmetic)
        bitwiseCount += 1;
      if (t != ExpressionType::mixed && u != t)
        t = ExpressionType::mixed;
      if (bitwiseCount > 1)
        return false;
    }
    return true;
  }

  bool factor(ExpressionType &t) {
    if (isOp('(')) {
      ++pos;
      if (!inclusiveDisjunction(t))
        return false;
      if (!isOp(')'))
        return false;
      ++pos;
      return true;
    }
    if (isOp('~'))
      return bitwiseNegated(t);
    if (isOp('-'))
      return negative(t);
    return terminal(t);
  }

  bool bitwiseNegated(ExpressionType &t) {
    while (isOp('~'))
      ++pos;
    if (isOp('(')) {
      ++pos;
      if (!inclusiveDisjunction(t) || t == ExpressionType::mixed)
        return false;
      if (!isOp(')'))
        return false;
      ++pos;
      return true;
    }
    return terminal(t);
  }

  bool negative(ExpressionType &t) {
    while (isOp('-'))
      ++pos;
    if (isOp('(')) {
      ++pos;
      if (!inclusiveDisjunction(t))
        return false;
      if (!isOp(')'))
        return false;
      ++pos;
      if (t == ExpressionType::bitwise)
        t = ExpressionType::mixed;
      return true;
    }
    if (isOp('~'))
      return bitwiseNegated(t);
    terminal(t); // its verdict is not used (as in check_negative_expression)
    if (t == ExpressionType::bitwise)
      t = ExpressionType::mixed;
    return true;
  }

  bool terminal(ExpressionType &t) {
    if (isKind(PrintedToken::Var)) {
      ++pos;
      t = ExpressionType::bitwise;
      return true;
    }
    if (!isKind(PrintedToken::Num)) {
      t = ExpressionType::arithmetic;
      return false;
    }
    ++pos;
    if (isOp('P')) {
      ++pos;
      if (isOp('(')) {
        ++pos;
        bool valid = inclusiveDisjunction(t);
        if (t != ExpressionType::arithmetic)
          return false;
        if (!valid || !isOp(')')) {
          t = ExpressionType::arithmetic;
          return false;
        }
        ++pos;
        t = ExpressionType::arithmetic;
        return true;
      }
      if (isKind(PrintedToken::Num))
        ++pos; // check_constant's verdict is not used
      t = ExpressionType::arithmetic;
      return true;
    }
    t = ExpressionType::arithmetic;
    return true;
  }
};

// Whether check_variable reads `s` as one variable: [A-Za-z][A-Za-z0-9_]*.
bool checkerReadsName(const std::string &s) {
  auto letter = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  if (s.empty() || !letter(s[0]))
    return false;
  for (char c : s)
    if (!letter(c) && !(c >= '0' && c <= '9') && c != '_')
      return false;
  return true;
}

} // namespace

namespace LSiMBA {

bool MBAChecker::check_tree(const MBA::Node &n) {
  std::vector<PrintedToken> toks;
  bool viaTokens = MBA::printedTokens(n, toks);
  for (const auto &t : toks)
    if (t.kind == PrintedToken::Var && !checkerReadsName(*t.name))
      viaTokens = false;
  if (!viaTokens)
    return check_expression(const_cast<MBA::Node &>(n).toString());
  bool r = TokenChecker(toks).check();
  if (MBA::textCheckEnabled() &&
      r != check_expression(const_cast<MBA::Node &>(n).toString())) {
    fprintf(stderr, "SIMBA_TEXT_CHECK: check_tree differs for %s\n",
            const_cast<MBA::Node &>(n).toString().c_str());
    abort();
  }
  return r;
}

} // namespace LSiMBA

namespace LSiMBA {

MBAChecker::MBAChecker() { this->idx = 0; }

bool MBAChecker::check_expression(const std::string &expression) {
  this->expr = expression;
  this->idx = 0;

  ExpressionType Type;
  auto valid = this->check_inclusive_disjunction(Type);
  if (!valid)
    return false;

  while (this->idx < this->expr.size() && this->has_space()) {
    this->skip_space();
  }

  return this->idx == this->expr.size();
}

bool MBAChecker::check_inclusive_disjunction(ExpressionType &ExprType) {
  auto valid = this->check_exclusive_disjunction(ExprType);
  if (!valid) {
    return false;
  }

  if (ExprType == ExpressionType::mixed && this->peek() == '|') {
    return false;
  }

  while (this->peek() == '|') {
    this->get();

    ExpressionType t;
    auto valid = this->check_exclusive_disjunction(t);
    if (!valid || t != ExprType) {
      return false;
    }
  }

  return true;
}

bool MBAChecker::check_exclusive_disjunction(ExpressionType &ExprType) {
  auto valid = this->check_conjunction(ExprType);
  if (!valid) {
    return false;
  }

  if (ExprType == ExpressionType::mixed && this->peek() == '^') {
    return false;
  }

  while (this->peek() == '^') {
    this->get();

    ExpressionType t;
    auto valid = this->check_conjunction(t);
    if (!valid || t != ExprType) {
      return false;
    }
  }

  return true;
}

bool MBAChecker::check_conjunction(ExpressionType &ExprType) {
  auto valid = this->check_sum(ExprType);
  if (!valid) {
    return false;
  }

  if (ExprType == ExpressionType::mixed && this->peek() == '&') {
    return false;
  }

  while (this->peek() == '&') {
    this->get();

    ExpressionType t;
    auto valid = this->check_sum(t);
    if (!valid || t != ExprType) {
      return false;
    }
  }

  return true;
}

bool MBAChecker::check_sum(ExpressionType &ExprType) {
  auto valid = this->check_product(ExprType);
  if (!valid) {
    return false;
  }

  while (this->peek() == '+' || this->peek() == '-') {
    this->get();

    ExpressionType t;
    auto valid = this->check_product(t);
    if (!valid) {
      return false;
    }

    if (ExprType == ExpressionType::bitwise ||
        (ExprType != ExpressionType::mixed && t != ExprType)) {
      ExprType = ExpressionType::mixed;
    }
  }

  return true;
}

bool MBAChecker::check_product(ExpressionType &ExprType) {
  auto valid = this->check_factor(ExprType);
  if (!valid) {
    return false;
  }

  int bitwiseCount = (ExprType != 1);

  while (this->peek() == '*') {
    this->get();

    ExpressionType t;
    auto valid = this->check_factor(t);
    if (!valid) {
      return false;
    }

    if (t != ExpressionType::arithmetic) {
      bitwiseCount += 1;
    }

    if (ExprType != ExpressionType::mixed && t != ExprType) {
      ExprType = ExpressionType::mixed;
    }

    if (bitwiseCount > 1) {
      return false;
    }
  }

  return true;
}

bool MBAChecker::check_factor(ExpressionType &ExprType) {
  if (this->peek() == '(') {
    this->get();

    auto valid = check_inclusive_disjunction(ExprType);
    if (!valid) {
      return false;
    }

    if (this->peek() != ')') {
      return false;
    }
    this->get();

    return true;
  }

  if (this->has_bitwise_negated_expression()) {
    return check_bitwise_negated_expression(ExprType);
  }

  if (this->has_negative_expression()) {
    return check_negative_expression(ExprType);
  }

  return this->check_terminal(ExprType);
}

bool MBAChecker::check_bitwise_negated_expression(ExpressionType &ExprType) {
  this->get();

  while (this->has_bitwise_negated_expression()) {
    this->get();
  }

  if (this->peek() == '(') {
    this->get();
    auto valid = this->check_inclusive_disjunction(ExprType);
    if (!valid || ExprType == ExpressionType::mixed) {
      return false;
    }
    if (this->peek() != ')') {
      return false;
    }
    this->get();

    return true;
  }

  return this->check_terminal(ExprType);
}

bool MBAChecker::check_negative_expression(ExpressionType &ExprType) {
  this->get();

  while (this->has_negative_expression()) {
    this->get();
  }

  if (this->peek() == '(') {
    this->get();
    auto valid = this->check_inclusive_disjunction(ExprType);
    if (!valid) {
      return false;
    }
    if (this->peek() != ')') {
      return false;
    }
    this->get();

    if (ExprType == ExpressionType::bitwise) {
      ExprType = ExpressionType::mixed;
    }

    return true;
  }

  if (this->has_bitwise_negated_expression()) {
    return this->check_bitwise_negated_expression(ExprType);
  }

  auto valid = this->check_terminal(ExprType);
  if (ExprType == ExpressionType::bitwise) {
    ExprType = ExpressionType::mixed;
  }

  return true;
}

bool MBAChecker::check_terminal(ExpressionType &ExprType) {
  if (this->has_variable()) {
    auto Valid = this->check_variable();
    ExprType = ExpressionType::bitwise;
    return Valid;
  }

  auto valid = this->check_constant();
  if (!valid) {
    ExprType = ExpressionType::arithmetic;
    return false;
  }

  if (this->peek() == '*' && this->peek_next() == '*') {
    this->get();
    this->get();

    if (this->peek() == '(') {
      this->get();
      auto valid = this->check_inclusive_disjunction(ExprType);
      if (ExprType != ExpressionType::arithmetic) {
        return false;
      }
      if (!valid) {
        ExprType = ExpressionType::arithmetic;
        return false;
      }
      if (this->peek() != ')') {
        ExprType = ExpressionType::arithmetic;
        return false;
      }
      this->get();
      ExprType = ExpressionType::arithmetic;
      return true;
    }

    auto valid = this->check_constant();
    ExprType = ExpressionType::arithmetic;
    return true;
  }

  ExprType = ExpressionType::arithmetic;
  return true;
}

bool MBAChecker::check_variable() {
  this->get();

  while (this->has_decimal_digit() || this->has_letter() ||
         this->peek() == '_') {
    this->get();
  }

  return true;
}

bool MBAChecker::check_constant() {
  if (this->has_binary_constant()) {
    return this->check_binary_constant();
  }

  if (this->has_hex_constant()) {
    return this->check_hex_constant();
  }

  return this->check_decimal_constant();
}

bool MBAChecker::check_binary_constant() {
  // Skip '0' and 'b'.
  this->get();
  this->get();

  if (this->peek() != '0' && this->peek() != '1') {
    return false;
  }

  while (this->peek() == '0' || this->peek() == '1') {
    this->get();
  }

  return true;
}

bool MBAChecker::check_hex_constant() {
  this->get();
  this->get();

  if (!this->has_hex_digit()) {
    return false;
  }

  while (this->has_hex_digit()) {
    this->get();
  }

  return true;
}

bool MBAChecker::check_decimal_constant() {
  if (!this->has_decimal_digit()) {
    return false;
  }

  while (this->has_decimal_digit()) {
    this->get();
  }

  return true;
}

char MBAChecker::get() {
  char c = this->peek();
  this->idx += 1;

  while (this->has_space()) {
    this->skip_space();
  }

  return c;
}

void MBAChecker::skip_space() { this->idx += 1; }

char MBAChecker::peek() {
  if (this->idx >= this->expr.size()) {
    return '\0';
  }

  return this->expr.at(this->idx);
}

bool MBAChecker::has_bitwise_negated_expression() {
  return this->peek() == '~';
}

bool MBAChecker::has_negative_expression() { return this->peek() == '-'; }

bool MBAChecker::has_binary_constant() {
  return this->peek() == '0' && this->peek_next() == 'b';
}

bool MBAChecker::has_hex_constant() {
  return this->peek() == '0' && this->peek_next() == 'x';
}

bool MBAChecker::has_hex_digit() {
  auto c = this->peek();
  if ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
    return true;
  }

  return false;
}

bool MBAChecker::has_decimal_digit() {
  auto c = this->peek();
  if (c >= '0' && c <= '9') {
    return true;
  }

  return false;
}

bool MBAChecker::has_variable() { return this->has_letter(); }

bool MBAChecker::has_letter() {
  auto c = this->peek();
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
    return true;
  }

  return false;
}

bool MBAChecker::has_space() { return this->peek() == ' '; }

char MBAChecker::peek_next() {
  if (this->idx >= (this->expr.size() - 1))
    return '\0';

  return this->expr.at(this->idx + 1);
}

}; // namespace LSiMBA