// Text-free counterparts of printing a tree and reading the text back; see
// TreeText.h.
#include "TreeText.h"

#include <cstdio>
#include <cstdlib>

#include "llvm/ADT/SmallString.h"

#include "Parser.h"

namespace LSiMBA {
namespace MBA {

namespace {

using Tok = PrintedToken;

int rank(NodeType t) { return static_cast<int>(t); }

// The constant as the 128-bit value the parser builds from its decimal text.
MBAValue signedValue(const Node &n) {
  return n.constant.getBitWidth() == 128 ? n.constant
                                         : n.constant.sextOrTrunc(128);
}

MBAValue magnitude(const Node &n) {
  MBAValue v = signedValue(n);
  return v.isNegative() ? -v : v;
}

bool readsAsOneName(const std::string &s);

// Whether the parser reads `s` back as one variable name:
// [A-Za-z][A-Za-z0-9_]* optionally followed by [digits].
bool readsAsOneName(const std::string &s) {
  auto letter = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  auto digit = [](char c) { return c >= '0' && c <= '9'; };
  if (s.empty() || !letter(s[0]))
    return false;
  size_t i = 1;
  while (i < s.size() && (digit(s[i]) || letter(s[i]) || s[i] == '_'))
    ++i;
  if (i == s.size())
    return true;
  if (s[i] != '[')
    return false;
  ++i;
  while (i < s.size() && digit(s[i]))
    ++i;
  return i + 1 == s.size() && s[i] == ']';
}

class Emitter {
public:
  Emitter(std::vector<Tok> &out, const std::vector<std::string> *varNames)
      : out(out), varNames(varNames) {}

  // Appends the tokens of n.toStringImpl(parens, -1, varNames); false for a
  // tree this does not mirror.
  bool emit(const Node &n, bool parens) {
    if (parens)
      op('(');
    switch (n.type) {
    case NodeType::CONSTANT: {
      if (signedValue(n).isNegative())
        op('-');
      Tok t{Tok::Num};
      t.node = &n;
      out.push_back(t);
      break;
    }
    case NodeType::VARIABLE: {
      const std::string *name = &n.vname;
      if (varNames) {
        if (n.vidx < 0 || size_t(n.vidx) >= varNames->size())
          return false;
        name = &(*varNames)[n.vidx];
      }
      if (!readsAsOneName(*name))
        return false;
      Tok t{Tok::Var};
      t.name = name;
      out.push_back(t);
      break;
    }
    case NodeType::POWER:
      if (n.children.size() != 2 ||
          !emit(*n.children[0], rank(n.children[0]->type) > rank(NodeType::VARIABLE)))
        return false;
      op('P');
      if (!emit(*n.children[1], rank(n.children[1]->type) > rank(NodeType::VARIABLE)))
        return false;
      break;
    case NodeType::NEGATION:
      if (n.children.empty())
        return false;
      op('~');
      if (!emit(*n.children[0], rank(n.children[0]->type) > rank(NodeType::NEGATION)))
        return false;
      break;
    case NodeType::PRODUCT: {
      if (n.children.empty())
        return false;
      size_t start = out.size();
      for (size_t i = 0; i < n.children.size(); ++i) {
        if (i)
          op('*');
        if (!emit(*n.children[i], rank(n.children[i]->type) > rank(NodeType::PRODUCT)))
          return false;
        // "-1*rest" is written "-rest".
        if (i == 0 && n.children.size() > 1 && out.size() == start + 2 &&
            out[start].kind == Tok::Op && out[start].op == '-' &&
            out[start + 1].kind == Tok::Num && magnitude(*out[start + 1].node) == 1) {
          out.pop_back();
          skipNextMul = true;
        }
      }
      break;
    }
    case NodeType::SUM:
      if (n.children.empty())
        return false;
      for (size_t i = 0; i < n.children.size(); ++i) {
        bool p = rank(n.children[i]->type) > rank(NodeType::SUM);
        if (i && (p || !startsWithMinus(*n.children[i])))
          op('+');
        if (!emit(*n.children[i], p))
          return false;
      }
      break;
    case NodeType::CONJUNCTION:
    case NodeType::EXCL_DISJUNCTION:
    case NodeType::INCL_DISJUNCTION: {
      if (n.children.empty())
        return false;
      char c = n.type == NodeType::CONJUNCTION        ? '&'
               : n.type == NodeType::EXCL_DISJUNCTION ? '^'
                                                      : '|';
      for (size_t i = 0; i < n.children.size(); ++i) {
        if (i)
          op(c);
        if (!emit(*n.children[i], rank(n.children[i]->type) > rank(n.type)))
          return false;
      }
      break;
    }
    default:
      return false;
    }
    if (parens)
      op(')');
    return true;
  }

private:
  std::vector<Tok> &out;
  const std::vector<std::string> *varNames;
  // Set after "-1" was cut down to "-": the '*' that follows goes too.
  bool skipNextMul = false;

  void op(char c) {
    if (c == '*' && skipNextMul) {
      skipNextMul = false;
      return;
    }
    Tok t{Tok::Op};
    t.op = c;
    out.push_back(t);
  }

  // Whether n.toStringImpl(false, ...) starts with '-'.
  static bool startsWithMinus(const Node &n) {
    switch (n.type) {
    case NodeType::CONSTANT:
      return signedValue(n).isNegative();
    case NodeType::POWER:
      return rank(n.children[0]->type) <= rank(NodeType::VARIABLE) &&
             startsWithMinus(*n.children[0]);
    case NodeType::PRODUCT:
    case NodeType::SUM:
    case NodeType::CONJUNCTION:
    case NodeType::EXCL_DISJUNCTION:
    case NodeType::INCL_DISJUNCTION:
      return !n.children.empty() &&
             rank(n.children[0]->type) <= rank(n.type) &&
             startsWithMinus(*n.children[0]);
    default:
      return false;
    }
  }
};

bool emitTokens(const Node &n, std::vector<Tok> &out,
                const std::vector<std::string> *varNames = nullptr) {
  out.clear();
  Emitter e(out, varNames);
  return e.emit(n, false);
}

// Token accessors for the parser: the printed tokens of a tree and the owned
// tokens of TreeText.h.
bool isOpTok(const Tok &t, char c) { return t.kind == Tok::Op && t.op == c; }
bool isVarTok(const Tok &t) { return t.kind == Tok::Var; }
bool isNumTok(const Tok &t) { return t.kind == Tok::Num; }
const std::string &nameOf(const Tok &t) { return *t.name; }
MBAValue valueOf(const Tok &t) { return magnitude(*t.node); }

bool isOpTok(const Token &t, char c) { return t.kind == Token::Op && t.op == c; }
bool isVarTok(const Token &t) { return t.kind == Token::Var; }
bool isNumTok(const Token &t) { return t.kind == Token::Num; }
const std::string &nameOf(const Token &t) { return t.name; }
MBAValue valueOf(const Token &t) {
  MBAValue v(128, t.lo);
  if (t.hi != 0)
    v |= MBAValue(128, t.hi).shl(64);
  return v;
}

// The parser of Parser.cpp over tokens instead of characters (same
// productions, same tree building, same failures).
template <class T> class TokenParser {
public:
  TokenParser(const std::vector<T> &toks, int bitCount, bool modRed)
      : toks(toks), bitCount(bitCount), modRed(modRed) {}

  std::shared_ptr<Node> parseExpression() {
    auto root = parseInclusiveDisjunction();
    if (pos != toks.size())
      return nullptr;
    return root;
  }

private:
  const std::vector<T> &toks;
  int bitCount;
  bool modRed;
  size_t pos = 0;

  std::shared_ptr<Node> newNode(NodeType t) {
    return std::make_shared<Node>(t, bitCount, modRed);
  }
  bool isOp(char c) const { return pos < toks.size() && isOpTok(toks[pos], c); }

  std::shared_ptr<Node> multiplyByMinusOne(std::shared_ptr<Node> node) {
    if (node->type == NodeType::CONSTANT) {
      node->constant = -node->constant;
      return node;
    }
    if (node->type == NodeType::PRODUCT) {
      if (node->children[0]->type == NodeType::CONSTANT) {
        node->children[0]->constant = -node->children[0]->constant;
        return node;
      }
      auto minusOne = newNode(NodeType::CONSTANT);
      minusOne->constant = MBAOps::fromSigned(-1);
      node->children.insert(node->children.begin(), minusOne);
      return node;
    }
    auto minusOne = newNode(NodeType::CONSTANT);
    minusOne->constant = MBAOps::fromSigned(-1);
    auto prod = newNode(NodeType::PRODUCT);
    prod->children = {minusOne, node};
    return prod;
  }

  std::shared_ptr<Node> parseFactor() {
    if (isOp('~')) {
      ++pos;
      auto node = newNode(NodeType::NEGATION);
      auto child = parseFactor();
      if (!child)
        return nullptr;
      node->children = {child};
      return node;
    }
    if (isOp('-')) {
      ++pos;
      auto node = parseFactor();
      if (!node)
        return nullptr;
      return multiplyByMinusOne(node);
    }
    return parsePower();
  }

  std::shared_ptr<Node> parsePower() {
    auto base = parseTerminal();
    if (!base)
      return nullptr;
    if (!isOp('P'))
      return base;
    auto node = newNode(NodeType::POWER);
    node->children.push_back(base);
    ++pos;
    auto exp = parseTerminal();
    if (!exp)
      return nullptr;
    node->children.push_back(exp);
    if (isOp('P'))
      return nullptr; // nested power
    return node;
  }

  std::shared_ptr<Node> parseTerminal() {
    if (isOp('(')) {
      ++pos;
      auto node = parseInclusiveDisjunction();
      if (!node)
        return nullptr;
      if (!isOp(')'))
        return nullptr;
      ++pos;
      return node;
    }
    if (pos < toks.size() && isVarTok(toks[pos])) {
      auto node = newNode(NodeType::VARIABLE);
      node->vname = nameOf(toks[pos]);
      ++pos;
      return node;
    }
    if (pos < toks.size() && isNumTok(toks[pos])) {
      auto node = newNode(NodeType::CONSTANT);
      node->constant = valueOf(toks[pos]);
      ++pos;
      return node;
    }
    return nullptr; // no digit where a constant is expected
  }

  std::shared_ptr<Node> parseProduct() {
    auto acc = parseFactor();
    if (!acc)
      return nullptr;
    while (isOp('*')) {
      ++pos;
      auto child = parseFactor();
      if (!child)
        return nullptr;
      if (acc->type == NodeType::PRODUCT) {
        acc->children.push_back(child);
      } else {
        auto node = newNode(NodeType::PRODUCT);
        node->children.push_back(acc);
        node->children.push_back(child);
        acc = node;
      }
    }
    return acc;
  }

  std::shared_ptr<Node> parseSum() {
    auto child = parseProduct();
    if (!child)
      return nullptr;
    if (!isOp('+') && !isOp('-'))
      return child;
    auto node = newNode(NodeType::SUM);
    node->children.push_back(child);
    while (isOp('+') || isOp('-')) {
      bool negative = isOp('-');
      ++pos;
      child = parseProduct();
      if (!child)
        return nullptr;
      node->children.push_back(negative ? multiplyByMinusOne(child) : child);
    }
    return node;
  }

  std::shared_ptr<Node> parseChain(NodeType t, char c,
                                   std::shared_ptr<Node> (TokenParser<T>::*sub)()) {
    auto child = (this->*sub)();
    if (!child)
      return nullptr;
    if (!isOp(c))
      return child;
    auto node = newNode(t);
    node->children.push_back(child);
    while (isOp(c)) {
      ++pos;
      child = (this->*sub)();
      if (!child)
        return nullptr;
      node->children.push_back(child);
    }
    return node;
  }

  std::shared_ptr<Node> parseConjunction() {
    return parseChain(NodeType::CONJUNCTION, '&', &TokenParser<T>::parseSum);
  }
  std::shared_ptr<Node> parseExclusiveDisjunction() {
    return parseChain(NodeType::EXCL_DISJUNCTION, '^',
                      &TokenParser<T>::parseConjunction);
  }
  std::shared_ptr<Node> parseInclusiveDisjunction() {
    return parseChain(NodeType::INCL_DISJUNCTION, '|',
                      &TokenParser<T>::parseExclusiveDisjunction);
  }
};

std::string printed(const Node &n, const std::vector<std::string> *varNames = nullptr) {
  return const_cast<Node &>(n).toString(false, -1, varNames);
}

size_t decimalDigits(const MBAValue &v) {
  if (v.getActiveBits() <= 64) {
    uint64_t x = v.getZExtValue();
    size_t d = 1;
    while (x >= 10) {
      x /= 10;
      ++d;
    }
    return d;
  }
  llvm::SmallString<48> s;
  v.toString(s, 10, /*Signed=*/false);
  return s.size();
}

[[noreturn]] void textCheckFailed(const char *what, const Node &n) {
  fprintf(stderr, "SIMBA_TEXT_CHECK: %s differs from the text way for %s\n",
          what, printed(n).c_str());
  std::abort();
}

} // namespace

bool printedTokens(const Node &n, std::vector<PrintedToken> &out,
                   const std::vector<std::string> *varNames) {
  return emitTokens(n, out, varNames);
}

MBAValue printedMagnitude(const PrintedToken &t) { return magnitude(*t.node); }

char printedFirstChar(const Node &n) {
  std::vector<Tok> toks;
  char c;
  if (!emitTokens(n, toks) || toks.empty())
    c = printed(n)[0];
  else if (toks[0].kind == Tok::Op)
    c = toks[0].op == 'P' ? '*' : toks[0].op;
  else if (toks[0].kind == Tok::Var)
    c = (*toks[0].name)[0];
  else {
    llvm::SmallString<48> d;
    magnitude(*toks[0].node).toString(d, 10, /*Signed=*/false);
    c = d[0];
  }
  if (textCheckEnabled() && c != printed(n)[0])
    textCheckFailed("printedFirstChar", n);
  return c;
}

bool textCheckEnabled() {
  static const bool on = std::getenv("SIMBA_TEXT_CHECK") != nullptr;
  return on;
}

bool sameTree(const Node *a, const Node *b) {
  if (!a || !b)
    return a == b;
  if (a->type != b->type || a->bitCount != b->bitCount ||
      a->modRed != b->modRed || a->children.size() != b->children.size())
    return false;
  if (a->type == NodeType::CONSTANT &&
      (a->constant.getBitWidth() != b->constant.getBitWidth() ||
       a->constant != b->constant))
    return false;
  if (a->type == NodeType::VARIABLE && a->vname != b->vname)
    return false;
  for (size_t i = 0; i < a->children.size(); ++i)
    if (!sameTree(a->children[i].get(), b->children[i].get()))
      return false;
  return true;
}

std::shared_ptr<Node> reparse(const Node &n, int bitCount, bool reduceConstants,
                              const std::vector<std::string> *varNames) {
  std::vector<Tok> toks;
  std::shared_ptr<Node> r;
  bool viaTokens = emitTokens(n, toks, varNames);
  if (viaTokens)
    r = TokenParser<Tok>(toks, bitCount, reduceConstants).parseExpression();
  else
    r = parse(printed(n, varNames), bitCount, reduceConstants);
  if (viaTokens && textCheckEnabled() &&
      !sameTree(r.get(), parse(printed(n, varNames), bitCount, reduceConstants).get()))
    textCheckFailed("reparse", n);
  return r;
}

size_t printedLength(const Node &n) {
  std::vector<Tok> toks;
  if (!emitTokens(n, toks))
    return printed(n).size();
  size_t len = 0;
  for (const Tok &t : toks) {
    switch (t.kind) {
    case Tok::Op: len += t.op == 'P' ? 2 : 1; break;
    case Tok::Var: len += t.name->size(); break;
    case Tok::Num: len += decimalDigits(magnitude(*t.node)); break;
    }
  }
  if (textCheckEnabled() && len != printed(n).size())
    textCheckFailed("printedLength", n);
  return len;
}

bool printsEqual(const Node &a, const Node &b) {
  std::vector<Tok> ta, tb;
  if (!emitTokens(a, ta) || !emitTokens(b, tb))
    return printed(a) == printed(b);
  bool eq = ta.size() == tb.size();
  for (size_t i = 0; eq && i < ta.size(); ++i) {
    const Tok &x = ta[i], &y = tb[i];
    if (x.kind != y.kind)
      eq = false;
    else if (x.kind == Tok::Op)
      eq = x.op == y.op;
    else if (x.kind == Tok::Var)
      eq = *x.name == *y.name;
    else
      eq = magnitude(*x.node) == magnitude(*y.node);
  }
  if (textCheckEnabled() && eq != (printed(a) == printed(b)))
    textCheckFailed("printsEqual", a);
  return eq;
}

namespace {
std::string numText(const Token &t) {
  if (t.hi == 0)
    return std::to_string(t.lo);
  llvm::SmallString<48> d;
  valueOf(t).toString(d, 10, /*Signed=*/false);
  return std::string(d.str());
}
} // namespace

std::string renderTokens(const Tokens &toks) {
  std::string s;
  for (const Token &t : toks) {
    switch (t.kind) {
    case Token::Op:
      if (t.op == 'P')
        s += "**";
      else
        s += t.op;
      break;
    case Token::Var:
    case Token::Raw: s += t.name; break;
    case Token::Num: s += numText(t); break;
    }
  }
  return s;
}

size_t tokensLength(const Tokens &toks) {
  size_t len = 0;
  for (const Token &t : toks) {
    switch (t.kind) {
    case Token::Op: len += t.op == 'P' ? 2 : 1; break;
    case Token::Var:
    case Token::Raw: len += t.name.size(); break;
    case Token::Num: len += decimalDigits(valueOf(t)); break;
    }
  }
  return len;
}

std::shared_ptr<Node> parseTokens(const Tokens &toks, int bitCount,
                                  bool reduceConstants) {
  for (const Token &t : toks)
    if (t.kind == Token::Raw)
      return parse(renderTokens(toks), bitCount, reduceConstants);
  auto r = TokenParser<Token>(toks, bitCount, reduceConstants).parseExpression();
  if (textCheckEnabled()) {
    std::string s = renderTokens(toks);
    if (!sameTree(r.get(), parse(s, bitCount, reduceConstants).get())) {
      fprintf(stderr, "SIMBA_TEXT_CHECK: parseTokens differs from the text way for %s\n",
              s.c_str());
      std::abort();
    }
  }
  return r;
}

void treeTokens(const Node &n, Tokens &out, const std::vector<std::string> *varNames) {
  out.clear();
  std::vector<Tok> toks;
  if (!emitTokens(n, toks, varNames)) {
    std::string s = printed(n, varNames);
    if (!lexTokens(s, out)) {
      // Not the parser's notation: one name token carrying the text keeps
      // the text and its length (the parse of it fails, as the text's does).
      out.clear();
      Token raw = Token::mkVar(s);
      raw.kind = Token::Raw;
      out.push_back(raw);
    }
    return;
  }
  out.reserve(toks.size());
  for (const Tok &t : toks) {
    switch (t.kind) {
    case Tok::Op: out.push_back(Token::mkOp(t.op)); break;
    case Tok::Var: out.push_back(Token::mkVar(*t.name)); break;
    case Tok::Num: {
      MBAValue v = magnitude(*t.node);
      Token k = Token::mkNum(v.extractBitsAsZExtValue(64, 0));
      k.hi = v.extractBitsAsZExtValue(64, 64);
      out.push_back(k);
      break;
    }
    }
  }
  if (textCheckEnabled() && renderTokens(out) != printed(n, varNames))
    textCheckFailed("treeTokens", n);
}

bool lexTokens(const std::string &s, Tokens &out) {
  out.clear();
  auto letter = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  };
  auto digit = [](char c) { return c >= '0' && c <= '9'; };
  size_t i = 0;
  while (i < s.size()) {
    char c = s[i];
    if (c == '*' && i + 1 < s.size() && s[i + 1] == '*') {
      out.push_back(Token::mkOp('P'));
      i += 2;
    } else if (std::string("()+-*~&^|").find(c) != std::string::npos) {
      out.push_back(Token::mkOp(c));
      ++i;
    } else if (digit(c)) {
      size_t j = i;
      while (j < s.size() && digit(s[j]))
        ++j;
      // A number the parser reads as decimal (not 0x / 0b, not glued to a
      // name).
      if (j < s.size() && (letter(s[j]) || s[j] == '_' || s[j] == '['))
        return false;
      if (j - i > 1 && s[i] == '0')
        return false;
      MBAValue v(128, 0);
      if (j - i > 38)
        return false;
      v = MBAValue(128, llvm::StringRef(s.data() + i, j - i), 10);
      Token k = Token::mkNum(v.extractBitsAsZExtValue(64, 0));
      k.hi = v.extractBitsAsZExtValue(64, 64);
      out.push_back(k);
      i = j;
    } else if (letter(c)) {
      size_t j = i + 1;
      while (j < s.size() && (letter(s[j]) || digit(s[j]) || s[j] == '_'))
        ++j;
      if (j < s.size() && s[j] == '[') {
        ++j;
        while (j < s.size() && digit(s[j]))
          ++j;
        if (j >= s.size() || s[j] != ']')
          return false;
        ++j;
      }
      out.push_back(Token::mkVar(s.substr(i, j - i)));
      i = j;
    } else {
      return false;
    }
  }
  return true;
}

bool sameText(const Tokens &a, const Tokens &b) {
  bool raw = false;
  for (const Tokens *t : {&a, &b})
    for (const Token &k : *t)
      raw |= k.kind == Token::Raw;
  if (raw)
    return renderTokens(a) == renderTokens(b);
  // Without raw text, equal texts are equal tokens (a number or a name is
  // never next to another one).
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const Token &x = a[i], &y = b[i];
    if (x.kind != y.kind || x.op != y.op || x.lo != y.lo || x.hi != y.hi ||
        x.name != y.name)
      return false;
  }
  return true;
}

size_t hashText(const Tokens &toks) {
  // FNV-1a over the characters of the text.
  uint64_t h = 1469598103934665603ull;
  auto put = [&](char c) {
    h ^= static_cast<unsigned char>(c);
    h *= 1099511628211ull;
  };
  for (const Token &t : toks) {
    switch (t.kind) {
    case Token::Op:
      if (t.op == 'P') {
        put('*');
        put('*');
      } else {
        put(t.op);
      }
      break;
    case Token::Var:
    case Token::Raw:
      for (char c : t.name)
        put(c);
      break;
    case Token::Num:
      for (char c : numText(t))
        put(c);
      break;
    }
  }
  return static_cast<size_t>(h);
}

char tokensFront(const Tokens &t) {
  if (t.empty())
    return 0;
  const Token &k = t.front();
  if (k.kind == Token::Op)
    return k.op == 'P' ? '*' : k.op;
  if (k.kind == Token::Var || k.kind == Token::Raw)
    return k.name.front();
  return numText(k).front();
}

char tokensBack(const Tokens &t) {
  if (t.empty())
    return 0;
  const Token &k = t.back();
  if (k.kind == Token::Op)
    return k.op == 'P' ? '*' : k.op;
  if (k.kind == Token::Var || k.kind == Token::Raw)
    return k.name.back();
  return static_cast<char>('0' + valueOf(k).urem(10));
}

} // namespace MBA
} // namespace LSiMBA
