// Text-free counterparts of printing a tree and reading the text back.
//
// The simplifiers used to hand expressions to each other as text: a tree was
// printed with Node::toString and the receiver parsed it again. These
// functions give the same results from the tree directly:
//
//   reparse(n, w, r)     == parse(n.toString(), w, r)
//   printedLength(n)     == n.toString().size()
//   printsEqual(a, b)    == (a.toString() == b.toString())
//
// "The same" is exact, down to the parser's quirks (a sum inside a sum comes
// back flattened, "-1*" comes back as a negation, a negative constant under
// ** fails to parse, ...). They work on the tokens Node::toString would write
// and on a copy of the parser's grammar over those tokens. Trees they do not
// mirror (the >> / % nodes the parser rewrites into bit terms, variable names
// the parser would not read back as one name) take the text way.
//
// With SIMBA_TEXT_CHECK set in the environment each call also does it the
// text way and aborts on a difference.
#ifndef MBA_TREETEXT_H
#define MBA_TREETEXT_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Node.h"

namespace LSiMBA {
namespace MBA {

/// One token of the text Node::toString writes, for code that reads that
/// text (the parser, the linear-MBA grammar check). A negative constant is
/// two tokens, '-' and its magnitude, as the readers see it.
struct PrintedToken {
  enum Kind : unsigned char { Op, Num, Var } kind;
  /// Op: one of ( ) + - * ~ & ^ | and 'P' for **.
  char op = 0;
  /// Num: the constant node (the number is its magnitude).
  const Node *node = nullptr;
  /// Var: the name.
  const std::string *name = nullptr;
};

/// The tokens of n.toString(false, -1, varNames); false for a tree they do
/// not cover (the >> / % nodes, names the parser would not read back as one
/// name), which then has to take the text way.
bool printedTokens(const Node &n, std::vector<PrintedToken> &out,
                   const std::vector<std::string> *varNames = nullptr);

/// The number of a Num token.
MBAValue printedMagnitude(const PrintedToken &t);

/// n.toString()[0].
char printedFirstChar(const Node &n);

/// parse(n.toString(false, -1, varNames), bitCount, reduceConstants).
std::shared_ptr<Node> reparse(const Node &n, int bitCount,
                              bool reduceConstants = true,
                              const std::vector<std::string> *varNames = nullptr);

/// n.toString().size().
size_t printedLength(const Node &n);

/// a.toString() == b.toString().
bool printsEqual(const Node &a, const Node &b);

/// Whether two trees are the same node for node (type, width, constant,
/// variable name and children; not the simplifiers' scratch fields).
bool sameTree(const Node *a, const Node *b);

/// Whether SIMBA_TEXT_CHECK is set.
bool textCheckEnabled();

/// An expression as the tokens of its text, for code that builds expressions
/// piece by piece in the parser's notation (the GAMBA linear simplifier's
/// candidates): the text's properties and its tree without the text.
struct Token {
  /// Raw: text that is not in this notation (the >> and % the parser
  /// rewrites, ...); parseTokens reads tokens with Raw ones as text.
  enum Kind : unsigned char { Op, Num, Var, Raw } kind = Op;
  /// Op: one of ( ) + - * ~ & ^ | and 'P' for **.
  char op = 0;
  /// Num: the (unsigned) number, lo + 2^64 hi.
  uint64_t lo = 0, hi = 0;
  /// Var: the name; Raw: the text.
  std::string name;

  static Token mkOp(char c) {
    Token t;
    t.op = c;
    return t;
  }
  static Token mkNum(uint64_t v) {
    Token t;
    t.kind = Num;
    t.lo = v;
    return t;
  }
  static Token mkVar(const std::string &n) {
    Token t;
    t.kind = Var;
    t.name = n;
    return t;
  }
};
using Tokens = std::vector<Token>;

/// The text of the tokens.
std::string renderTokens(const Tokens &t);
/// renderTokens(t).size().
size_t tokensLength(const Tokens &t);
/// parse(renderTokens(t), bitCount, reduceConstants).
std::shared_ptr<Node> parseTokens(const Tokens &t, int bitCount,
                                  bool reduceConstants);
/// The tokens of n.toString(false, -1, varNames) (through the text for the
/// trees printedTokens does not cover).
void treeTokens(const Node &n, Tokens &out,
                const std::vector<std::string> *varNames = nullptr);
/// The tokens of a text made of the parser's operators, decimal numbers
/// and names (renderTokens(out) == s); false for anything else.
bool lexTokens(const std::string &s, Tokens &out);
/// renderTokens(a) == renderTokens(b).
bool sameText(const Tokens &a, const Tokens &b);
/// A hash of renderTokens(t) (equal texts hash alike).
size_t hashText(const Tokens &t);
struct TextHash {
  size_t operator()(const Tokens &t) const { return hashText(t); }
};
struct TextEqual {
  bool operator()(const Tokens &a, const Tokens &b) const { return sameText(a, b); }
};
/// The first and the last character of renderTokens(t) (0 if empty).
char tokensFront(const Tokens &t);
char tokensBack(const Tokens &t);

} // namespace MBA
} // namespace LSiMBA

#endif // MBA_TREETEXT_H
