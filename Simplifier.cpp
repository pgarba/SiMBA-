#include "Simplifier.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/Regex.h"
#include "llvm/Support/raw_ostream.h"

#include <math.h>
#include <atomic>
#include <cassert>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "BitwiseList.h"
#include "MBA/Node.h"
#include "MBA/Parser.h"
#include "MBA/TreeText.h"
#include "CSiMBA.h"
#include "MBAChecker.h"
#include "Modulo.h"
#include "ShuttingYard.h"
#include "Z3Prover.h"
#include "veque.h"

using namespace llvm;
using namespace std;

extern llvm::cl::OptionCategory SiMBAOpt;

cl::opt<std::string> PythonPath("python-path", cl::Optional,
                                cl::desc("Path to Python binary"),
                                cl::value_desc("python-path"),
                                cl::init("python"), cl::cat(SiMBAOpt));

cl::opt<bool> RedisCache("enable-redis-cache", cl::Optional,
                         cl::desc("Enable redis cache in GAMBA"),
                         cl::value_desc("redis-cache"), cl::init(false),
                         cl::cat(SiMBAOpt));

cl::opt<bool> EnableSHR("enable-shr", cl::Optional,
                        cl::desc("Enable SHR in external solving in GAMBA"),
                        cl::value_desc("enable-shr"), cl::init(true),
                        cl::cat(SiMBAOpt));

cl::opt<bool> EnableMod(
    "enable-mod-red", cl::Optional,
    cl::desc("Enable modulo reduction of constants in GAMBA"),
    cl::value_desc("enable-mod-red"), cl::init(false), cl::cat(SiMBAOpt));

static std::atomic<bool> WarnOnce{false};

namespace LSiMBA {
Simplifier::Simplifier(int bitCount, bool runParallel, const std::string &expr)
    : bitCount(0), vnumber(0), SP64(expr.at(0)) {
  this->init(bitCount, runParallel, expr);
};

Simplifier::Simplifier(int bitCount, bool runParallel, int VNumber,
                       std::vector<llvm::APInt> ResultVector)
    : bitCount(0), vnumber(0), SP64(VNumber * bitCount) {
  this->groupsizes = {1};
  this->bitCount = bitCount;
  this->modulus = getModulus(bitCount);  // pow(2, bitCount);
  this->originalVariables = {};
  this->originalExpression = "";
  this->vnumber = VNumber;

  // fill result vector
  for (const APInt &v : ResultVector) {
    this->resultVector.push_back(v);
  }

  this->RunParallel = runParallel;
  this->MaxThreadCount = thread::hardware_concurrency();

  // create fake variables
  for (int i = 0; i < this->vnumber; i++) {
    char c = 'a' + i;
    string strC = string(1, c);
    this->originalVariables.push_back(strC);
  }

  // Store initial result vector for later use
  this->initialResultVector = this->resultVector;

  this->init_groupsizes();
}

namespace {
// Whether the text constructor's variable scan (VarAndConstsRegEx) would
// find `name` as one variable.
bool scansAsOneVariable(const std::string &name) {
  if (name.empty() || !isalpha(static_cast<unsigned char>(name[0])))
    return false;
  for (char c : name)
    if (!isalnum(static_cast<unsigned char>(c)) && c != '_')
      return false;
  return true;
}
} // namespace

Simplifier::Simplifier(int bitCount, bool runParallel,
                       const std::shared_ptr<MBA::Node> &expr)
    : bitCount(0), vnumber(0), SP64(MBA::printedFirstChar(*expr)) {
  std::vector<std::string> names;
  expr->collectVariables(names);
  for (auto &n : names)
    if (!scansAsOneVariable(n)) {
      // Names the text scan would read differently: take the text way.
      this->init(bitCount, runParallel, expr->toString());
      return;
    }

  this->groupsizes = {1};
  this->bitCount = bitCount;
  this->modulus = getModulus(bitCount);
  this->originalExpression = "";
  this->RunParallel = runParallel;
  this->MaxThreadCount = thread::hardware_concurrency();
  std::sort(names.begin(), names.end());
  this->originalVariables = names;
  this->vnumber = names.size();
  this->init_groupsizes();

  // The truth table, as init_result_vector computes it from the text.
  this->inputTree = expr->getCopy();
  this->inputTree->enumerateVariables(this->originalVariables);
  this->resultVector.clear();
  std::vector<uint64_t> par(this->vnumber);
  for (int i = 0; i < (1 << this->vnumber); i++) {
    for (int j = 0; j < this->vnumber; j++)
      par[j] = (i >> j) & 1;
    this->resultVector.push_back(
        APInt(bitCount, this->inputTree->eval(par), false, true));
  }
  this->initialResultVector = this->resultVector;
}

void Simplifier::init(int bitCount, bool runParallel, const std::string &expr) {
  this->groupsizes = {1};
  this->bitCount = bitCount;
  this->modulus = getModulus(bitCount);
  this->originalVariables = {};
  this->originalExpression = expr;
  this->vnumber = 0;
  this->resultVector = {};

  this->RunParallel = runParallel;
  this->MaxThreadCount = thread::hardware_concurrency();

  this->parse_and_replace_variables();
  this->init_groupsizes();
  this->init_result_vector();
}

std::string &Simplifier::get_vname(int i) {
  if (this->varMap.find(i) != this->varMap.end())
    return this->varMap.at(i);
  else

    this->varMap[i] = "X[" + std::to_string(i) + "]";
  return this->varMap[i];
}

void Simplifier::fillResultSet(std::vector<llvm::APInt> &resultSet,
                               std::vector<llvm::APInt> &inputVector) {
  for (auto &v : inputVector) {
    // Check if v is in resultSet
    bool Found = false;
    for (auto &vs : resultSet) {
      if (v.zextOrTrunc(vs.getBitWidth()).eq(vs)) {
        // if (vs.eq(v)) {
        Found = true;
        break;
      }
    }

    if (Found) continue;

    resultSet.push_back(v);
  }
}

llvm::APInt Simplifier::mod_red(const llvm::APInt &n, bool Signed) {
  int OldBitWidth = n.getBitWidth();

  if (Signed) {
    // return n.srem(this->modulus);
    return n.sextOrTrunc(this->modulus.getBitWidth())
        .srem(this->modulus)
        .trunc(OldBitWidth);
  } else {
    // return n.urem(this->modulus);
    return n.sextOrTrunc(this->modulus.getBitWidth())
        .urem(this->modulus)
        .trunc(OldBitWidth);
  }
}

int exec(std::string &cmd, std::string &output) {
#ifdef _WIN32
  // if cmd to long popen will crash
  if (cmd.size() > 62000) return 1;

  std::shared_ptr<FILE> pipe(_popen(cmd.c_str(), "r"), _pclose);
#else
  std::shared_ptr<FILE> pipe(popen(cmd.c_str(), "r"), pclose);
#endif
  if (!pipe) return 1;

  char buffer[10000];
  while (!feof(pipe.get())) {
    if (fgets(buffer, 10000, pipe.get()) != NULL) {
      std::string temp = buffer;

      // Check for "*** ... simplified to"
      const std::string SimplifiedTo = "*** ... simplified to ";
      if (!strncmp(temp.c_str(), SimplifiedTo.c_str(), SimplifiedTo.size())) {
        output = temp.substr(SimplifiedTo.size());
        output.erase(std::remove(output.begin(), output.end(), '\n'),
                     output.cend());

        return 0;
      }

      // Check for Error:
      const std::string Error = "Error: ";
      if (!strncmp(temp.c_str(), Error.c_str(), Error.size())) {
        errs() << "[!] External simplifier failed: " << temp << "\n";
        return 1;
      }
    }
  }

  // Something went wrong
  return 1;
}

bool Simplifier::external_simplifier(
    llvm::StringRef expr, std::string &simp_exp, bool useZ3, bool fastCheck,
    const llvm::StringRef ExternalSimplifierPath, int BitWidth, bool Debug) {
  // >> is not supported
  if (!EnableSHR && expr.find(">>") != std::string::npos) {
    if (Debug && !WarnOnce.exchange(true))
      outs() << "[!] '>>' operator not supported!\n";
    return false;
  }

  // Replace '>>' with '>'
  std::string exprStr = expr.str();
  Simplifier::replaceAllStrings(exprStr, ">>", ">");
  expr = exprStr;

  // Check if file exists with llvm
  if (!sys::fs::exists(ExternalSimplifierPath)) {
    errs() << "[!] External simplifier file does not exist: "
           << ExternalSimplifierPath << "\n";
    return false;
  }

  // Execute external simplifier
  std::string output = "";
  std::string cmd = "";

  // Check if ExternalSimplifierPath end with py
  if (ExternalSimplifierPath.contains(".py")) {
    cmd = PythonPath + " " + ExternalSimplifierPath.str() + " \"" + expr.str() +
          "\"" + " -b " + to_string(BitWidth);
  } else {
    cmd = ExternalSimplifierPath.str() + " \"" + expr.str() + "\"" + " -b " +
          to_string(BitWidth);
  }

  if (RedisCache) {
    cmd += " -r";
  }

  if (EnableMod) {
    cmd += " -m";
  }

  auto exitCode = exec(cmd, output);

  if (exitCode != 0) {
    return false;
  }

  // Check if output is valid
  if (output.empty()) {
    // Might be a timeout or other error
    return false;
  }

  simp_exp = output;

  return true;
}

Simplifier::LinComb Simplifier::simplifyLinComb() {
  LinComb simpl;

  if (this->vnumber > 3) {
    simpl = this->simplify_generic();
    this->try_simplify_fewer_variables(simpl);
  } else {
    std::vector<APInt> resultSet;
    fillResultSet(resultSet, this->resultVector);

    if (resultSet.size() == 1) {
      simpl = this->simplify_one_value(resultSet);
    } else {
      simpl = this->simplify_generic();
      this->try_refine(simpl);
    }
  }
  return simpl;
}

bool Simplifier::simplify(std::string &simp_exp, bool useZ3, bool fastCheck) {
  if (this->inputTree) {
    // Built from a tree: check on the tree, write the result as text.
    std::shared_ptr<MBA::Node> tree;
    bool Result = this->simplify(tree, useZ3, fastCheck);
    simp_exp = tree ? tree->toString() : "";
    return Result;
  }

  LinComb e = this->simplifyLinComb();
  std::string simpl = this->render(e, /*xNames=*/true);

  // Do fast verify
  bool Result = true;
  if (fastCheck) {
    if (!this->probably_equivalent(this->originalExpression, simpl)) {
      Result = false;
    }
  }

  // Replace variables back
  simpl = this->render(e, /*xNames=*/false);
  this->replace_variables_back(originalExpression);

  if (Result && useZ3 &&
      this->verify_mba_unsat(simpl, this->originalExpression)) {
    printf(
        "[Error] Simplified expression is not equivalent "
        "to original one!");
    Result = false;
  }

  simp_exp = simpl;

  return Result;
}

bool Simplifier::simplify(std::shared_ptr<MBA::Node> &simp, bool useZ3,
                          bool fastCheck) {
  if (!this->inputTree) {
    // Built from text (or a tree with names only the text reads right).
    std::string text;
    bool Result = this->simplify(text, useZ3, fastCheck);
    simp = text.empty() ? nullptr : MBA::parse(text, bitCount);
    return Result;
  }

  LinComb e = this->simplifyLinComb();
  bool Result = !fastCheck || this->probably_equivalent_tree(e);
  simp = this->buildTree(e, /*reduceConstants=*/true);
  // The Z3 check as on the texts: the result as written and the input as
  // printed.
  MBA::Tokens inputTokens;
  if (Result && useZ3)
    MBA::treeTokens(*this->inputTree, inputTokens);
  if (Result && useZ3 &&
      !proveReplacement(this->renderTokens(e), inputTokens, this->bitCount,
                        this->originalVariables)) {
    printf(
        "[Error] Simplified expression is not equivalent "
        "to original one!");
    Result = false;
  }
  return Result;
}

namespace {
// The bitwise list for n variables.
const std::vector<std::string> &bitwiseList(int n) {
  return n == 1 ? Bitwise_List_1 : n == 2 ? Bitwise_List_2 : Bitwise_List_3;
}

// Each list entry parsed once, with its variables X[k].
const MBA::Node &entryTree(int listVars, int entry) {
  static const std::vector<std::vector<std::shared_ptr<MBA::Node>>> trees = [] {
    std::vector<std::vector<std::shared_ptr<MBA::Node>>> t(4);
    for (int n = 1; n <= 3; ++n)
      for (auto &e : bitwiseList(n))
        t[n].push_back(MBA::parse(e, 64, false));
    return t;
  }();
  return *trees[listVars][entry];
}

// A copy of `n` at the given width with X[k] renamed to names[k].
std::shared_ptr<MBA::Node> instantiate(const MBA::Node &n, int bitCount,
                                       bool reduceConstants,
                                       const std::vector<std::string> &names) {
  auto r = std::make_shared<MBA::Node>(n.type, bitCount, reduceConstants);
  r->constant = n.constant;
  if (n.type == MBA::NodeType::VARIABLE)
    r->vname = names[std::stoi(n.vname.substr(2))];
  for (auto &c : n.children)
    r->children.push_back(instantiate(*c, bitCount, reduceConstants, names));
  return r;
}
} // namespace

std::string Simplifier::nameOf(int i, bool xNames) {
  return xNames ? this->get_vname(i) : this->originalVariables[i];
}

std::string Simplifier::entryText(const Term &t) const {
  std::string e = bitwiseList(t.listVars)[t.entry];
  if (t.toggle)
    e = e[0] == '~' ? e.substr(1) : "~" + e;
  return e;
}

std::string Simplifier::termText(const Term &t, bool xNames) {
  if (t.kind == Term::Constant)
    return std::to_string(t.value);
  std::string body;
  if (t.kind == Term::Conjunction) {
    for (size_t i = 0; i < t.vars.size(); ++i)
      body += (i ? "&" : "") + this->nameOf(t.vars[i], xNames);
    if (t.vars.size() > 1)
      body = "(" + body + ")";
  } else {
    // Each X[k] of the entry becomes the name of variable vars[k], in one
    // pass (renaming one at a time would rename a new name again).
    std::string e = this->entryText(t);
    for (size_t i = 0; i < e.size(); ++i) {
      if (e.compare(i, 2, "X[") == 0) {
        size_t close = e.find(']', i);
        body += this->nameOf(t.vars[std::stoi(e.substr(i + 2, close - i - 2))], xNames);
        i = close;
      } else {
        body += e[i];
      }
    }
  }
  return t.hasCoeff ? std::to_string(t.value) + "*" + body : body;
}

std::string Simplifier::render(const LinComb &e, bool xNames) {
  std::string text;
  for (size_t i = 0; i < e.terms.size(); ++i)
    text += (i ? "+" : "") + this->termText(e.terms[i], xNames);
  if (e.bare && this->wrapped(e))
    text = text.substr(1, text.size() - 2);
  return text;
}

// The tables' entries as tokens (with their X[k] names), built once.
static const std::vector<MBA::Tokens> &bitwiseTokens(int n) {
  static std::vector<MBA::Tokens> lists[4];
  static std::once_flag once[4];
  std::call_once(once[n], [n] {
    for (auto &e : bitwiseList(n)) {
      MBA::Tokens t;
      bool ok = MBA::lexTokens(e, t);
      (void)ok;
      assert(ok && "bitwise table entry not in the parser's notation");
      lists[n].push_back(std::move(t));
    }
  });
  return lists[n];
}

MBA::Tokens Simplifier::renderTokens(const LinComb &e) {
  MBA::Tokens out;
  for (size_t i = 0; i < e.terms.size(); ++i) {
    const Term &t = e.terms[i];
    if (i)
      out.push_back(MBA::Token::mkOp('+'));
    if (t.kind == Term::Constant) {
      out.push_back(MBA::Token::mkNum(t.value));
      continue;
    }
    if (t.hasCoeff) {
      out.push_back(MBA::Token::mkNum(t.value));
      out.push_back(MBA::Token::mkOp('*'));
    }
    if (t.kind == Term::Conjunction) {
      if (t.vars.size() > 1)
        out.push_back(MBA::Token::mkOp('('));
      for (size_t k = 0; k < t.vars.size(); ++k) {
        if (k)
          out.push_back(MBA::Token::mkOp('&'));
        out.push_back(MBA::Token::mkVar(this->nameOf(t.vars[k], false)));
      }
      if (t.vars.size() > 1)
        out.push_back(MBA::Token::mkOp(')'));
      continue;
    }
    // The entry (toggled), each X[k] the name of variable vars[k].
    const MBA::Tokens &entry = bitwiseTokens(t.listVars)[t.entry];
    size_t start = out.size();
    if (t.toggle && !(entry[0].kind == MBA::Token::Op && entry[0].op == '~'))
      out.push_back(MBA::Token::mkOp('~'));
    for (size_t k = t.toggle && entry[0].kind == MBA::Token::Op && entry[0].op == '~'
                        ? 1
                        : 0;
         k < entry.size(); ++k) {
      MBA::Token tok = entry[k];
      if (tok.kind == MBA::Token::Var)
        tok.name = this->nameOf(t.vars[std::atoi(tok.name.c_str() + 2)], false);
      out.push_back(std::move(tok));
    }
    (void)start;
  }
  if (e.bare && this->wrapped(e) && out.size() >= 2) {
    out.erase(out.begin());
    out.pop_back();
  }
  if (MBA::textCheckEnabled() && MBA::renderTokens(out) != this->render(e, false)) {
    fprintf(stderr, "SIMBA_TEXT_CHECK: renderTokens differs: %s vs %s\n",
            MBA::renderTokens(out).c_str(), this->render(e, false).c_str());
    abort();
  }
  return out;
}

bool Simplifier::wrapped(const LinComb &e) const {
  if (e.empty())
    return false;
  auto front = [&](const Term &t) {
    if (t.kind == Term::Constant || t.hasCoeff)
      return '0'; // a digit
    if (t.kind == Term::Conjunction)
      return t.vars.size() > 1 ? '(' : 'X';
    return this->entryText(t)[0];
  };
  auto back = [&](const Term &t) {
    if (t.kind == Term::Constant)
      return '0';
    if (t.kind == Term::Conjunction)
      return t.vars.size() > 1 ? ')' : ']';
    return this->entryText(t).back();
  };
  return front(e.terms.front()) == '(' && back(e.terms.back()) == ')';
}

std::shared_ptr<MBA::Node> Simplifier::buildTree(const LinComb &e,
                                                 bool reduceConstants) {
  using MBA::Node;
  using MBA::NodeType;
  auto node = [&](NodeType t) {
    return std::make_shared<Node>(t, bitCount, reduceConstants);
  };
  auto constant = [&](uint64_t v) {
    auto c = node(NodeType::CONSTANT);
    c->constant = MBA::MBAValue(128, v);
    return c;
  };
  auto variable = [&](int i) {
    auto v = node(NodeType::VARIABLE);
    v->vname = this->originalVariables[i];
    return v;
  };
  auto term = [&](const Term &t) -> std::shared_ptr<Node> {
    if (t.kind == Term::Constant)
      return constant(t.value);
    std::shared_ptr<Node> body;
    if (t.kind == Term::Conjunction) {
      if (t.vars.size() == 1) {
        body = variable(t.vars[0]);
      } else {
        body = node(NodeType::CONJUNCTION);
        for (int v : t.vars)
          body->children.push_back(variable(v));
      }
    } else {
      std::vector<std::string> names;
      for (int v : t.vars)
        names.push_back(this->originalVariables[v]);
      const Node &entry = entryTree(t.listVars, t.entry);
      // Toggling the outer '~' of the text: every entry that starts with '~'
      // is '~' applied to all of the rest.
      bool negated = bitwiseList(t.listVars)[t.entry][0] == '~';
      if (t.toggle && negated) {
        body = instantiate(*entry.children[0], bitCount, reduceConstants, names);
      } else {
        body = instantiate(entry, bitCount, reduceConstants, names);
        if (t.toggle) {
          auto n = node(NodeType::NEGATION);
          n->children = {body};
          body = n;
        }
      }
    }
    if (!t.hasCoeff)
      return body;
    auto p = node(NodeType::PRODUCT);
    p->children = {constant(t.value), body};
    return p;
  };
  if (e.terms.size() == 1)
    return term(e.terms[0]);
  auto sum = node(NodeType::SUM);
  for (auto &t : e.terms)
    sum->children.push_back(term(t));
  return sum;
}

bool Simplifier::probably_equivalent_tree(const LinComb &e) {
  auto result = this->buildTree(e, /*reduceConstants=*/true);
  result->enumerateVariables(this->originalVariables);
  auto f = [&](MBA::Node &n, llvm::SmallVector<APInt, 16> &par) {
    std::vector<uint64_t> x;
    for (auto &v : par)
      x.push_back(v.getZExtValue());
    return n.eval(x);
  };
  auto checkSample = [&](llvm::SmallVector<APInt, 16> &s) -> bool {
    return f(*this->inputTree, s) == f(*result, s);
  };
  auto makeSample = [&](uint64_t fill, int hot, uint64_t hotVal) {
    llvm::SmallVector<APInt, 16> s;
    for (int j = 0; j < this->vnumber; j++) {
      uint64_t v = (j == hot) ? hotVal : fill;
      s.push_back(APInt(this->modulus.getBitWidth(), v)
                      .urem(this->modulus)
                      .zextOrTrunc(bitCount));
    }
    return s;
  };
  // The samples of probably_equivalent, in its order.
  const uint64_t allOnes = (this->modulus - 1).getZExtValue();
  auto s = makeSample(0, -1, 0);
  if (!checkSample(s))
    return false;
  s = makeSample(allOnes, -1, allOnes);
  if (!checkSample(s))
    return false;
  for (int j = 0; j < this->vnumber; j++) {
    s = makeSample(0, j, 1);
    if (!checkSample(s))
      return false;
    s = makeSample(0, j, allOnes);
    if (!checkSample(s))
      return false;
  }
  llvm::SmallVector<APInt, 16> par;
  for (int i = 0; i < NUM_TEST_CASES; i++) {
    par.clear();
    for (int j = 0; j < this->vnumber; j++)
      par.push_back(APInt(this->modulus.getBitWidth(), SP64.next())
                        .urem(this->modulus)
                        .zextOrTrunc(bitCount));
    if (!checkSample(par))
      return false;
  }
  return true;
}

bool Simplifier::verify_mba_unsat(std::string &expr0, std::string &expr1) {
  return !proveReplacement(expr0, expr1, this->bitCount,
                           this->originalVariables);
}

bool Simplifier::probably_equivalent(std::string &expr0, std::string &expr1) {
  // Run in parallel if user wants and if there are more than 3 variables,
  // otherwise the performance is worse than in serial
  if (this->RunParallel && this->vnumber > 3) {
    return this->probably_equivalent_parallel(expr0, expr1);
  }

  auto f = [&](std::string &expr,
               llvm::SmallVector<APInt, 16> &par) -> uint64_t {
    auto n = eval(expr, par, bitCount);
    auto OldBitWidth = n.getBitWidth();
    if (n.isSignBitSet()) {
      // return n.srem(this->modulus).getZExtValue();
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .srem(this->modulus)
          .trunc(OldBitWidth)
          .getZExtValue();
    } else {
      // return n.urem(this->modulus).getZExtValue();
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .urem(this->modulus)
          .trunc(OldBitWidth)
          .getZExtValue();
    }
  };

  // if expr1 has no X[ then try to replace variables
  // happens when inner solver has replaced the variables back
  // Finally replace the variables by 'X<i>'.
  std::string expr1_replVar = expr1;
  for (int i = 0; i < this->vnumber; i++) {
    replace_all(expr1_replVar, this->originalVariables[i], this->get_vname(i));
  }

  llvm::SmallVector<APInt, 16> par;

  // Structured corner samples first (deterministic, no RNG): these hit the
  // edges of the input space that random sampling often misses (overflow /
  // sign-bit boundaries), at negligible cost. A mismatch here is a definite
  // counterexample, so we can bail immediately.
  auto checkSample = [&](llvm::SmallVector<APInt, 16> &s) -> bool {
    return f(expr0, s) == f(expr1_replVar, s);
  };
  auto makeSample = [&](uint64_t fill, int hot, uint64_t hotVal) {
    llvm::SmallVector<APInt, 16> s;
    s.reserve(this->vnumber);
    for (int j = 0; j < this->vnumber; j++) {
      uint64_t v = (j == hot) ? hotVal : fill;
      s.push_back(APInt(this->modulus.getBitWidth(), v)
                      .urem(this->modulus)
                      .zextOrTrunc(bitCount));
    }
    return s;
  };
  const uint64_t allOnes = (this->modulus - 1).getZExtValue();
  // all-zeros, all-ones
  {
    auto s = makeSample(0, -1, 0);
    if (!checkSample(s))
      return false;
    s = makeSample(allOnes, -1, allOnes);
    if (!checkSample(s))
      return false;
  }
  // unit vectors: one variable = 1 (or all-ones), rest 0
  for (int j = 0; j < this->vnumber; j++) {
    auto s = makeSample(0, j, 1);
    if (!checkSample(s))
      return false;
    s = makeSample(0, j, allOnes);
    if (!checkSample(s))
      return false;
  }

  // Then the random samples.
  for (int i = 0; i < NUM_TEST_CASES; i++) {
    par.clear();
    for (int j = 0; j < this->vnumber; j++) {
      // par.push_back(APInt(bitCount, SP64.next()).urem(this->modulus));
      par.push_back(APInt(this->modulus.getBitWidth(), SP64.next())
                        .urem(this->modulus)
                        .zextOrTrunc(bitCount));
    }

    // Compare results
    auto r0 = f(expr0, par);
    auto r1 = f(expr1_replVar, par);

    if (r0 != r1) {
      return false;
    }
  }

  return true;
}

bool Simplifier::probably_equivalent_parallel(std::string &expr0,
                                              std::string &expr1) {
  bool IsValid = true;

  auto f = [&](std::string &expr,
               llvm::SmallVector<APInt, 16> &par) -> uint64_t {
    auto n = eval(expr, par, bitCount);
    auto OldBitWidth = n.getBitWidth();
    if (n.isSignBitSet()) {
      // return n.srem(this->modulus).getZExtValue();
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .srem(this->modulus)
          .trunc(OldBitWidth)
          .getZExtValue();
    } else {
      // return n.urem(this->modulus).getZExtValue();
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .urem(this->modulus)
          .trunc(OldBitWidth)
          .getZExtValue();
    }
  };

  auto fcomp = [&](std::string expr0, std::string expr1) -> void {
    llvm::SmallVector<APInt, 16> par;
    for (int j = 0; j < this->vnumber; j++) {
      // par.push_back(APInt(bitCount, SP64.next()).urem(this->modulus));
      par.push_back(APInt(this->modulus.getBitWidth(), SP64.next())
                        .urem(this->modulus)
                        .zextOrTrunc(bitCount));
    }

    auto r0 = f(expr0, par);
    auto r1 = f(expr1, par);
    if (r0 != r1) {
      IsValid = false;
    }
  };

  // if expr1 has no X[ then try to replace variables
  // happens when inner solver has replaced the variables back
  std::string expr1_replVar = expr1;
  for (int i = 0; i < this->vnumber; i++) {
    replace_all(expr1_replVar, this->originalVariables[i], this->get_vname(i));
  }

  // Structured corner samples first (deterministic, serial): same edges as the
  // serial path. A mismatch is a definite counterexample, so bail before
  // spawning any threads.
  {
    auto checkSample = [&](llvm::SmallVector<APInt, 16> &s) -> bool {
      return f(expr0, s) == f(expr1_replVar, s);
    };
    auto makeSample = [&](uint64_t fill, int hot, uint64_t hotVal) {
      llvm::SmallVector<APInt, 16> s;
      s.reserve(this->vnumber);
      for (int j = 0; j < this->vnumber; j++) {
        uint64_t v = (j == hot) ? hotVal : fill;
        s.push_back(APInt(this->modulus.getBitWidth(), v)
                        .urem(this->modulus)
                        .zextOrTrunc(bitCount));
      }
      return s;
    };
    const uint64_t allOnes = (this->modulus - 1).getZExtValue();
    {
      auto s = makeSample(0, -1, 0);
      if (!checkSample(s))
        return false;
      s = makeSample(allOnes, -1, allOnes);
      if (!checkSample(s))
        return false;
    }
    for (int j = 0; j < this->vnumber; j++) {
      auto s = makeSample(0, j, 1);
      if (!checkSample(s))
        return false;
      s = makeSample(0, j, allOnes);
      if (!checkSample(s))
        return false;
    }
  }

  int CurThreadCount = 0;
  veque::veque<thread> threads;

  for (int i = 0; i < NUM_TEST_CASES; i++) {
    threads.push_back(thread(fcomp, expr0, expr1_replVar));

    CurThreadCount++;

    // Wait for one thread to finish
    if (CurThreadCount == this->MaxThreadCount) {
      threads.front().join();
      threads.pop_front();

      --CurThreadCount;
    }

    if (!IsValid) break;
  }

  // Wait for threads to finish
  for (auto &t : threads) {
    if (t.joinable()) t.join();
  }

  return IsValid;
}

bool Simplifier::is_double_modulo(llvm::APInt &a, llvm::APInt &b) {
  // return ((2 * b) == a) || ((2 * b) == (a + this->modulus));
  //
  // a and b are residues mod `modulus` but may come with different bit
  // widths (comparing those asserts, and reads past a word without
  // assertions), and the second test used to add the modulus to b instead of
  // a. Both sides are taken as residues in one width that holds 2*b and
  // a + modulus.
  const unsigned W = this->modulus.getBitWidth() + 1;
  const llvm::APInt M = this->modulus.zextOrTrunc(W);
  const llvm::APInt A = a.zextOrTrunc(std::max(W, a.getBitWidth())).urem(M.zextOrTrunc(std::max(W, a.getBitWidth()))).zextOrTrunc(W);
  const llvm::APInt B = b.zextOrTrunc(std::max(W, b.getBitWidth())).urem(M.zextOrTrunc(std::max(W, b.getBitWidth()))).zextOrTrunc(W);
  const llvm::APInt B2 = B.shl(1);
  return B2 == A || B2 == A + M;
}

void Simplifier::append_term_refinement(LinComb &expr, const APInt &r1,
                                        bool IsrAlt, const APInt &rAlt) {
  std::vector<APInt> t;
  for (auto &r2 : this->resultVector) {
    auto r2_ex = r2.sextOrTrunc(r1.getBitWidth());
    if (r2_ex == r1 || (IsrAlt && (r2_ex == rAlt))) {
      t.push_back(APInt(bitCount, 1));
    } else {
      t.push_back(APInt(bitCount, 0));
    }
  }

  Term term;
  term.kind = Term::Entry;
  term.listVars = this->vnumber;
  term.entry = this->get_bitwise_index_for_vector(t, 0);
  for (int k = 0; k < this->vnumber; k++)
    term.vars.push_back(k);
  if (!(r1 == 1)) {
    term.hasCoeff = true;
    term.value = r1.getZExtValue();
  }
  expr.terms.push_back(term);
}

Simplifier::LinComb
Simplifier::expression_for_each_unique_value(std::vector<APInt> &resultSet) {
  LinComb expr;
  for (auto &r : resultSet) {
    if (r.isZero() == false) {
      this->append_term_refinement(expr, r, false, APInt(bitCount, 0));
    }
  }
  // (The text stripped a '(' here when resultSet held one value; every
  // caller has two or more.)
  return expr;
}

Simplifier::LinComb Simplifier::try_find_negated_single_expression(
    std::vector<APInt> &resultSet) {
  if (resultSet.size() != 2) {
    llvm::report_fatal_error("resultSet.size() != 2");
  }

  auto a = resultSet[0];
  auto b = resultSet[1];

  auto aDouble = this->is_double_modulo(a, b);
  auto bDouble = this->is_double_modulo(b, a);

  if (!aDouble && !bDouble) {
    return {};
  }

  // Make sure that b is double a.
  if (aDouble) {
    auto ta = a;
    a = b;
    b = ta;
  }

  if (this->resultVector[0] == b) {
    return {};
  }

  auto coeff = this->mod_red(-a, true);

  std::vector<APInt> t;
  for (auto &r : this->resultVector) {
    t.push_back(APInt(bitCount, r == b));
  }

  Term term;
  term.kind = Term::Entry;
  term.listVars = this->vnumber;
  term.entry = this->get_bitwise_index_for_vector(t, 0);
  term.toggle = true;
  for (int k = 0; k < this->vnumber; k++)
    term.vars.push_back(k);
  if (!(coeff == 1)) {
    term.hasCoeff = true;
    term.value = coeff.getZExtValue();
  }
  LinComb e;
  e.terms.push_back(term);
  return e;
}

Simplifier::LinComb Simplifier::try_eliminate_unique_value(
    std::vector<llvm::APInt> &uniqueValues) {
  int l = uniqueValues.size();

  // NOTE: Would be possible also for higher l, implementation is generic.

  // Try to get rid of a value by representing it as a sum of the others.
  for (int i = 0; i < l - 1; i++) {
    for (int j = i + 1; j < l; j++) {
      for (int k = 0; k < l; k++) {
        if (k == i || k == j) continue;

        if (this->is_sum_modulo(uniqueValues[i], uniqueValues[j],
                                uniqueValues[k])) {
          LinComb simpler;
          for (int i1 = i; i1 <= j; i1++) {
            this->append_term_refinement(simpler, uniqueValues[i1], true,
                                         uniqueValues[k]);
          }

          if (l > 3) {
            std::vector<llvm::APInt>
                resultSet;  //(uniqueValues.begin(), uniqueValues.end());
            fillResultSet(resultSet, uniqueValues);

            // resultSet.erase(uniqueValues[i]);
            auto It = std::remove(resultSet.begin(), resultSet.end(),
                                  uniqueValues[i]);
            resultSet.erase(It);

            // resultSet.erase(uniqueValues[j]);
            It = std::remove(resultSet.begin(), resultSet.end(),
                             uniqueValues[j]);
            resultSet.erase(It);

            // resultSet.erase(uniqueValues[k]);
            It = std::remove(resultSet.begin(), resultSet.end(),
                             uniqueValues[k]);
            resultSet.erase(It);

            while (resultSet.size() > 0) {
              auto r1 = *resultSet.begin();
              It = std::remove(resultSet.begin(), resultSet.end(), r1);
              resultSet.erase(It);

              this->append_term_refinement(simpler, r1, false,
                                           APInt(bitCount, 0));
            }
          }

          return simpler;
        }
      }
    }
  }

  if (l < 4) {
    return {};
  }

  // Finally, if we have more than 3 values, try to express one of them as
  // a sum of all others.
  auto sum = [](std::vector<APInt> &uniqueValues) -> APInt {
    llvm::APInt Sum(128, 0);
    for (auto &v : uniqueValues) {
      Sum += v.getZExtValue();
    }
    return Sum;
  };

  auto double128 = [](APInt &Value) -> APInt {
    llvm::APInt V128(128, Value.getZExtValue());
    V128 += V128;
    return V128;
  };

  auto SumUniqueValues = sum(uniqueValues);
  for (int i = 0; i < l; i++) {
    if (!(double128(uniqueValues[i]) == SumUniqueValues)) continue;

    LinComb simpler;
    for (int j = 0; j < l; j++) {
      if (i == j) continue;

      this->append_term_refinement(simpler, uniqueValues[j], true,
                                   uniqueValues[i]);

      return simpler;
    }
  }

  return {};
}

void Simplifier::try_refine(LinComb &expr) {
  // Use inital result vector.
  this->set_initial_result_vector();

  // The number of terms.
  int count = expr.terms.size();

  // The expression is already as simple as it can be.
  if (count <= 1) {
    return;
  }

  std::vector<APInt> resultSet;
  fillResultSet(resultSet, this->resultVector);

  int l = resultSet.size();
  if (l <= 1) {
    report_fatal_error("Expression is not simplified");
  }

  if (l == 2) {
    // (2) If only one nonzero value occurs and the result for all
    // variables being zero is zero, we can find a single expression.
    if (this->resultVector[0] == 0) {
      auto simpler = this->expression_for_each_unique_value(resultSet);
      if (this->wrapped(simpler)) {
        simpler.bare = true;
        expr = simpler;
        return;
      }
    }

    // (3) Check whether we can find one single negated term.
    auto simpler = this->try_find_negated_single_expression(resultSet);
    if (!simpler.empty()) {
      expr = simpler;
      return;
    }
  }

  // We cannot simplify the expression better.
  if (count <= 2) return;

  // If the first result is nonzero, this is the term's constant. Subtract it.
  auto constant = this->resultVector[0];
  if (constant != 0) {
    for (int i = 0; i < this->resultVector.size(); i++) {
      if (this->resultVector[i].getBitWidth() != constant.getBitWidth()) {
        this->resultVector[i] -=
            constant.sextOrTrunc(this->resultVector[i].getBitWidth());
      } else {
        this->resultVector[i] -= constant;
      }

      this->resultVector[i] = this->mod_red(
          this->resultVector[i], this->resultVector[i].isSignBitSet());
    }
  }

  resultSet.clear();
  fillResultSet(resultSet, this->resultVector);

  l = resultSet.size();

  if (l == 2) {
    // (4) In this case we know that the constant is nonzero since we
    // would have run into the case above otherwise.
    LinComb e;
    e.terms.push_back({Term::Constant, constant.getZExtValue()});
    for (auto &t : this->expression_for_each_unique_value(resultSet).terms)
      e.terms.push_back(t);
    expr = e;
    return;
  }

  if (l == 3 && constant == 0) {
    // (5) We can reduce the expression to two terms.
    expr = this->expression_for_each_unique_value(resultSet);
    return;
  }

  std::vector<APInt> uniqueValues;
  for (auto &r : resultSet) {
    if (r != 0) {
      uniqueValues.push_back(r);
    }
  }
  std::sort(uniqueValues.begin(), uniqueValues.end(), [](APInt &L, APInt &R) {
    if (L.getBitWidth() != R.getBitWidth()) {
      return !R.ule(L.sextOrTrunc(R.getBitWidth()));
    } else {
      return !R.ule(L);
    }
  });

  if (l == 4 && constant == 0) {
    // (6) We can still come down to 2 expressions if we can express one
    // value as a sum of the others.
    auto simpler = this->try_eliminate_unique_value(uniqueValues);
    if (!simpler.empty()) {
      expr = simpler;
      return;
    }
  }

  // NOTE: One may additionally want to try to find a sum of two negated
  // expressions, or one negated and one unnegated...

  // We cannot simplify the expression better.
  if (count == 3) {
    return;
  }

  if (constant == 0) {
    // (7) Since the previous attempts failed, the best we can do is find
    // three expressions corresponding to the three unique values.
    expr = this->expression_for_each_unique_value(resultSet);
    return;
  }

  // (8) Try to reduce the number of unique values by expressing one as a
  // combination of the others.
  auto simpler = this->try_eliminate_unique_value(uniqueValues);
  if (!simpler.empty()) {
    if (constant == 0) {
      expr = simpler;
      return;
    }
    LinComb e;
    e.terms.push_back({Term::Constant, constant.getZExtValue()});
    for (auto &t : simpler.terms)
      e.terms.push_back(t);
    expr = e;
    return;
  }
}

void Simplifier::append_conjunction(LinComb &expr, const llvm::APInt &coeff,
                                    std::vector<int> &variables) {
  if (variables.size() <= 0) {
    report_fatal_error("No variables in append_conjunction");
  }

  if (coeff == 0) {
    return;
  }

  Term term;
  term.kind = Term::Conjunction;
  term.vars = variables;
  if (coeff != 1) {
    term.hasCoeff = true;
    term.value = coeff.getZExtValue();
  }
  expr.terms.push_back(term);
}

bool Simplifier::are_variables_true(int n, std::vector<int> &variables,
                                    int start) {
  int prev = 0;

  for (int i = start; i < variables.size(); i++) {
    int v = variables.at(i);
    n >>= (v - prev);
    prev = v;

    if ((n & 1) == 0) {
      return false;
    }
  }

  return true;
}

void Simplifier::subtract_coefficient(const llvm::APInt &coeff, int firstStart,
                                      std::vector<int> &variables) {
  auto groupsize1 = this->groupsizes[variables[0]];
  auto period1 = 2 * groupsize1;

  for (int start = firstStart; start < this->resultVector.size();
       start += period1) {
    for (int i = start; i < (start + groupsize1); i++) {
      // The first variable is true by design of the for loops.
      if (i != firstStart && (variables.size() == 1 ||
                              this->are_variables_true(i, variables, 1))) {
        if (coeff.getBitWidth() == this->resultVector[i].getBitWidth()) {
          this->resultVector[i] -= coeff;
        } else {
          this->resultVector[i] -=
              coeff.sextOrTrunc(this->resultVector[i].getBitWidth());
        }
      }
    }
  }
}

Simplifier::LinComb Simplifier::simplify_generic() {
  int l = this->resultVector.size();
  LinComb expr;

  // The constant term.
  auto constant = this->mod_red(this->resultVector[0], true);
  for (int i = 1; i < l; i++) {
    this->resultVector[i] -=
        constant.sextOrTrunc(this->resultVector[i].getBitWidth());
  }

  if (!constant.isZero()) {
    expr.terms.push_back({Term::Constant, constant.getZExtValue()});
  }

  // # Append all conjunctions of variables (including trivial conjunctions
  // # of single variables) if their coefficients are nonzero
  std::vector<std::vector<int>> combinations;
  this->get_variable_combinations(combinations);

  for (auto &comb : combinations) {
    int index = 0;
    for (auto &v : comb) {
      index += this->groupsizes[v];
    }

    auto coeff = this->mod_red(this->resultVector[index], true);

    if (coeff == 0) continue;

    this->subtract_coefficient(coeff, index, comb);

    this->append_conjunction(expr, coeff, comb);
  }

  if (expr.empty()) {
    expr.terms.push_back({Term::Constant, 0});
    return expr;
  }

  // One term is written without its outer parentheses.
  if (expr.terms.size() == 1)
    expr.bare = true;

  return expr;
}

void Simplifier::try_simplify_fewer_variables(LinComb &expr) {
  // The variables the expression uses (simplify_generic writes only
  // conjunctions and a constant).
  std::vector<int> occuring;
  for (int v = 0; v < this->vnumber; v++) {
    bool used = false;
    for (auto &t : expr.terms)
      for (int x : t.vars)
        used |= x == v;
    if (used)
      occuring.push_back(v);
  }

  int vnumber = occuring.size();

  // No function available for more than 3.
  if (vnumber > 3) {
    return;
  }

  // The expression's truth table over those variables (the others are 0).
  auto tree = this->buildTree(expr, /*reduceConstants=*/true);
  tree->enumerateVariables(this->originalVariables);
  std::vector<APInt> innerResults;
  std::vector<uint64_t> par(this->vnumber, 0);
  for (int i = 0; i < (1 << vnumber); i++) {
    for (int j = 0; j < vnumber; j++)
      par[occuring[j]] = (i >> j) & 1;
    innerResults.push_back(APInt(bitCount, tree->eval(par), false, true));
  }

  Simplifier innerSimplifier(this->bitCount, this->RunParallel, vnumber,
                             innerResults);
  expr = innerSimplifier.simplifyLinComb();

  // Back to this simplifier's variables.
  for (auto &t : expr.terms)
    for (int &x : t.vars)
      x = occuring[x];
}

Simplifier::LinComb Simplifier::simplify_one_value(
    std::vector<llvm::APInt> &resultSet) {
  auto coefficient = *resultSet.begin();

  auto It = std::remove(resultSet.begin(), resultSet.end(), coefficient);
  resultSet.erase(It);

  LinComb e;
  e.terms.push_back(
      {Term::Constant,
       this->mod_red(coefficient, coefficient.isSignBitSet()).getZExtValue()});
  return e;
}

void Simplifier::get_variable_combinations(
    std::vector<std::vector<int>> &comb) {
  for (int v = 0; v < this->vnumber; v++) {
    comb.push_back({v});
  }

  auto New = this->vnumber;

  for (int count = 1; count < this->vnumber; count++) {
    int size = comb.size();
    int nnew = 0;
    for (int e = size - New; e < size; e++) {
      for (int v = comb[e].back() + 1; v < this->vnumber; v++) {
        auto newComb = comb[e];
        newComb.push_back(v);
        comb.push_back(newComb);
        nnew++;
      }
      New = nnew;
    }
  }
}

std::vector<std::string> Simplifier::getVariables(std::string &expr) {
  std::vector<std::string> Variables;

  auto varsAndConstants = rex(expr, VarAndConstsRegEx);

  std::set<std::string> varSet;
  for (auto &S : varsAndConstants) {
    if (S.front() != '0') varSet.insert(S);
  }

  // List of unique variables.
  for (auto &S : varSet) {
    Variables.push_back(S);
  }

  // # First sort in alphabetical order since it is nice to have, e.g., 'x'
  // preceding 'y'.
  std::sort(Variables.begin(), Variables.end());

  return Variables;
}

std::vector<std::string> Simplifier::rex(std::string &expr,
                                         const std::string &regex) {
  std::vector<std::string> result;

  std::regex word_regex(regex);

  auto words_begin = std::sregex_iterator(expr.begin(), expr.end(), word_regex);
  auto words_end = std::sregex_iterator();

  for (std::sregex_iterator i = words_begin; i != words_end; ++i) {
    std::smatch match = *i;
    std::string match_str = match.str();

    result.push_back(i->str());
  }

  return result;
}

void Simplifier::parse_and_replace_variables() {
  /*
   List of variables as well as binary or hexadecimal numbers (or
   potentially any illegal strings). We include these constants because
   we want to make sure not to consider parts of binary or hex numbers
   as variable names.
  */
  auto varsAndConstants =
      this->rex(this->originalExpression, VarAndConstsRegEx);

  std::set<std::string> varSet;
  for (auto &S : varsAndConstants) {
    if (S.front() != '0') varSet.insert(S);
  }

  // List of unique variables.
  for (auto &S : varSet) {
    this->originalVariables.push_back(S);
  }

  // # First sort in alphabetical order since it is nice to have, e.g., 'x'
  // preceding 'y'.
  std::sort(this->originalVariables.begin(), this->originalVariables.end());

  // Sort by length, but afterwards they have to be replaced in reverse
  // order in order not to replace substrings of variables.
  // std::sort(this->originalVariables.begin(), this->originalVariables.end());

  // List of binary or hex numbers.
  varSet.clear();
  for (auto &S : varsAndConstants) {
    if (S.front() == '0') varSet.insert(S);
  }

  // Again remove duplicates for efficiency.
  std::vector<std::string> constants;
  for (auto &S : varSet) {
    constants.push_back(S);
  }

  // # Sort the constants by length in order not to replace substrings of
  // larger numbers.
  std::sort(constants.begin(), constants.end(), std::greater<>());

  // Finally replace those numbers by their decimal equivalents.
  for (auto &c : constants) {
    if (c.size() <= 1) report_fatal_error("Constant is to small!");

    // convert to decimal string
    int64_t n = 0;
    auto valid = llvm::to_integer(c, n);
    if (!valid) {
      report_fatal_error("Could not parse integer!");
    }

    // create a string
    string strN = llvm::utostr(n);

    // replace all occurences
    replace_all(this->originalExpression, c, strN);
  }

  this->vnumber = this->originalVariables.size();

  // Finally replace the variables by 'X<i>', each where the scan found it
  // whole (replacing one name after the other renamed x inside x1).
  std::regex word(VarAndConstsRegEx);
  std::string renamed;
  size_t last = 0;
  const std::string &in = this->originalExpression;
  for (auto it = std::sregex_iterator(in.begin(), in.end(), word);
       it != std::sregex_iterator(); ++it) {
    const std::string name = it->str();
    if (name.front() == '0')
      continue;
    auto v = std::lower_bound(this->originalVariables.begin(),
                              this->originalVariables.end(), name);
    if (v == this->originalVariables.end() || *v != name)
      continue;
    renamed.append(in, last, it->position() - last);
    renamed += this->get_vname(int(v - this->originalVariables.begin()));
    last = it->position() + name.size();
  }
  renamed.append(in, last, std::string::npos);
  this->originalExpression = renamed;
}

void Simplifier::init_groupsizes() {
  for (int i = 1; i < this->vnumber; i++) {
    this->groupsizes.push_back(2 * this->groupsizes.back());
  }
}

void Simplifier::set_initial_result_vector() {
  this->resultVector = this->initialResultVector;
}

/*
  # Initialize the vector storing results of expression evaluation for all
  # truth value combinations, i.e., [e(0,0,...), e(1,0,...), e(0,1,...),
  # e(1,1,...)].
*/
void Simplifier::init_result_vector() {
  // Run in parallel if user wants and if there are more than 3 variables,
  // otherwise the performance is worse than in serial
  if (this->RunParallel && this->vnumber > 3) {
    this->init_result_vector_parallel();
    return;
  }

  auto f = [&](llvm::SmallVector<APInt, 16> &par) -> APInt {
    auto n = eval(this->originalExpression, par, bitCount);
    auto OldBitWidth = n.getBitWidth();
    if (n.isSignBitSet()) {
      // return n.srem(this->modulus);
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .srem(this->modulus)
          .trunc(OldBitWidth);
    } else {
      // return n.urem(this->modulus);
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .urem(this->modulus)
          .trunc(OldBitWidth);
    }
  };

  this->resultVector.clear();
  for (int i = 0; i < pow(2, this->vnumber); i++) {
    int n = i;
    llvm::SmallVector<APInt, 16> par;
    for (int j = 0; j < this->vnumber; j++) {
      par.push_back(APInt(bitCount, n & 1));
      n = n >> 1;
    }

    this->resultVector.push_back(f(par));
  }

  // Store initial result vector for later use
  this->initialResultVector = this->resultVector;
}

void Simplifier::init_result_vector_parallel() {
  auto f = [&](std::string expr, llvm::SmallVector<APInt, 16> par) -> APInt {
    auto n = eval(expr, par, bitCount);
    auto OldBitWidth = n.getBitWidth();
    if (n.isSignBitSet()) {
      // return n.srem(this->modulus);
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .srem(this->modulus)
          .trunc(OldBitWidth);
    } else {
      // return n.urem(this->modulus);
      return n.sextOrTrunc(this->modulus.getBitWidth())
          .urem(this->modulus)
          .trunc(OldBitWidth);
    }
  };

  int CurThreadCount = 0;
  veque::veque<future<APInt>> threads;

  this->resultVector.clear();
  for (int i = 0; i < pow(2, this->vnumber); i++) {
    llvm::SmallVector<APInt, 16> par;

    int n = i;
    for (int j = 0; j < this->vnumber; j++) {
      par.push_back(APInt(bitCount, n & 1));
      n = n >> 1;
    }

    threads.push_back(async(launch::async, f, this->originalExpression, par));
    CurThreadCount++;

    // Wait for first thread to finish, should be ok as they all take the same
    // expression
    if (CurThreadCount == this->MaxThreadCount) {
      this->resultVector.push_back(threads.front().get());
      threads.pop_front();

      --CurThreadCount;
    }
  }

  // Get remaining thread results
  for (auto &t : threads) {
    this->resultVector.push_back(t.get());
  }
}

void Simplifier::replace_variables_back(std::string &expr) {
  for (int i = 0; i < this->vnumber; i++) {
    std::string vname = this->get_vname(i);
    std::string var = this->originalVariables[i];
    size_t pos = 0;
    while ((pos = expr.find(vname, pos)) != std::string::npos) {
      expr.replace(pos, vname.length(), var);
      pos += var.length();
    }
  }
}

std::string Simplifier::strip(const std::string &inpt) {
  auto start_it = inpt.begin();
  auto end_it = inpt.rbegin();
  while (std::isspace(*start_it)) ++start_it;
  while (std::isspace(*end_it)) ++end_it;
  return std::string(start_it, end_it.base());
}

void Simplifier::replaceAllStrings(std::string &str, const std::string &from,
                                   const std::string &to) {
  size_t start_pos = 0;
  while ((start_pos = str.find(from, start_pos)) != std::string::npos) {
    str.replace(start_pos, from.length(), to);
    start_pos += to.length();
  }
}

const std::vector<std::string> &Simplifier::get_bitwise_list() {
  if (this->vnumber != 1 && this->vnumber != 2 && this->vnumber != 3) {
    report_fatal_error("[!] Error: Only 1, 2 or 3 variables are supported!");
  }

  if (this->vnumber == 1) {
    return Bitwise_List_1;
  } else if (this->vnumber == 2) {
    return Bitwise_List_2;
  } else if (this->vnumber == 3) {
    return Bitwise_List_3;
  }

  // unreachable
  report_fatal_error("");
}

int Simplifier::get_bitwise_index_for_vector(std::vector<llvm::APInt> &vector,
                                             int offset) {
  int index = 0;
  int add = 1;

  for (int i = 0; i < vector.size() - 1; i++) {
    if (vector[i + 1] != offset) {
      index += add;
    }
    add <<= 1;
  }

  return index;
}

int Simplifier::get_bitwise_index(int offset) {
  return this->get_bitwise_index_for_vector(this->resultVector, offset);
}

bool Simplifier::is_sum_modulo(const llvm::APInt &s1, const llvm::APInt &s2,
                               const llvm::APInt &a) {
  // return ((s1 + s2) == a) || ((s1 + s2) == (a + this->modulus));
  if ((s1 + s2) == a) return true;

  auto S1 = s1.sextOrTrunc(this->modulus.getBitWidth());
  auto S2 = s2.sextOrTrunc(this->modulus.getBitWidth());
  auto A = a.sextOrTrunc(this->modulus.getBitWidth());

  if ((S1 + S2) == (A + this->modulus)) return true;

  return false;
}

void Simplifier::replace_all(std::string &str, const std::string &from,
                             const std::string &to) {
  size_t start_pos = 0;
  while ((start_pos = str.find(from, start_pos)) != std::string::npos) {
    str.replace(start_pos, from.length(), to);
    start_pos += to.length();
  }
}

bool Simplifier::simplify_linear_mba(std::string &expr, std::string &simp_expr,
                                     int bitCount, bool useZ3, bool checkLinear,
                                     bool fastCheck, bool runParallel) {
  MBAChecker C;
  if (checkLinear && !C.check_expression(expr)) {
    printf("Error: Input expression may be no linear MBA: %s\n", expr.c_str());
    return "";
  }

  Simplifier S(bitCount, runParallel, expr);
  auto R = S.simplify(simp_expr, useZ3, fastCheck);

  return R;
}

}  // namespace LSiMBA