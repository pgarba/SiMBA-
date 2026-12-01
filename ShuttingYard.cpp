#include <math.h>
#include <stdio.h>
#include <atomic>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>

#include <z3++.h>

#include "veque.h"

using namespace llvm;

class Token {
 public:
  enum class Type {
    Unknown,
    Number,
    Operator,
    LeftParen,
    RightParen,
    Variable
  };

  Token(Type type, const std::string &s, int precedence = -1,
        bool rightAssociative = false, bool unary = false)
      : type{type},
        str(s),
        precedence{precedence},
        rightAssociative{rightAssociative},
        unary{unary},
        ArgIndex{0} {}

  Type type;

  std::string str;

  int precedence;

  bool rightAssociative;

  bool unary;

  // Arg Index if Variable type
  int ArgIndex;
};

llvm::Value *castIfNeeded(llvm::Value *V0, llvm::Value *V1,
                          llvm::IRBuilder<> &Builder) {
  // Keep Pointers
  if (V0->getType()->isPointerTy()) return V0;
  if (V1->getType()->isPointerTy()) return V0;

  // Always cast to the higher type
  if (V0->getType()->getIntegerBitWidth() <
      V1->getType()->getIntegerBitWidth()) {
    V0 = Builder.CreateIntCast(V0, V1->getType(), false, "CastedVar");
  }

  return V0;
}

int8_t isVariable(const char *c, std::vector<std::string> *VNames) {
  if (VNames == nullptr) report_fatal_error("VNames is nullptr");

  for (int i = 0; i < VNames->size(); i++) {
    if (strncmp(c, (*VNames)[i].c_str(), (*VNames)[i].size()) == 0) return i;
  }

  return -1;
}

int countOperators(std::string &expr) {
  int OpCount = 0;
  for (const auto *p = expr.c_str(); *p; ++p) {
    switch (*p) {
      case '*':
        OpCount++;
        break;
      case '/':
        OpCount++;
        break;
      case '&':
        OpCount++;
        break;
      case '|':
        OpCount++;
        break;
      case '^':
        OpCount++;
        break;
      case '+':
        OpCount++;
        break;
      case '~':
        OpCount++;
        break;
      case '!':
        OpCount++;
        break;
      case '-':
        OpCount++;
        break;
      default:
        break;
    }
  }
  return OpCount;
}

// Tokenize an expression string. A string that cannot be tokenized (unknown
// character, malformed cast) is fatal by default; pass Ok to get *Ok = false
// back instead - callers that are only *checking* a candidate (eval() from
// verify()) must be able to reject it rather than abort the whole lift.
void exprToTokens(const std::string &expr, veque::veque<Token> &tokens,
                  bool detectVariables = false,
                  std::vector<std::string> *VNames = nullptr,
                  bool *Ok = nullptr) {
  if (Ok) *Ok = true;
  int Index;
  for (const auto *p = expr.c_str(); *p; ++p) {
    if (isblank(*p)) {
      // do nothing
    } else if (detectVariables && (Index = isVariable(p, VNames)) != -1) {
      // detected a variable
      auto t = Token{Token::Type::Variable, (*VNames)[Index]};
      t.ArgIndex = Index;
      tokens.push_back(t);

      // skip the variable name
      p += (*VNames)[Index].size() - 1;
    } else if (isdigit(*p)) {
      const auto *b = p;
      while (isdigit(*p)) {
        ++p;
      }
      const auto s = std::string(b, p);
      tokens.push_back(Token{Token::Type::Number, s});
      --p;
    } else if (strncmp(p, "sext[", 5) == 0 || strncmp(p, "zext[", 5) == 0) {
      // Materializable cast: op[SW:TW](operand). Emit a single unary Operator
      // token whose str is "s<SW>:<TW>" (sext) or "z<SW>:<TW>" (zext); the
      // following (operand) is tokenized normally.
      char op = *p;  // 's' (sext) or 'z' (zext)
      const char *bracket = p + 4;  // points at '['
      const char *colon = strchr(bracket, ':');
      const char *endBracket = strchr(bracket, ']');
      if (colon && endBracket && colon < endBracket) {
        std::string swStr(bracket + 1, colon);
        std::string twStr(colon + 1, endBracket);
        int sw = 0, tw = 0;
        try {
          sw = std::stoi(swStr);
          tw = std::stoi(twStr);
        } catch (...) {
          sw = 0;
          tw = 0;
        }
        std::string s = std::string(1, op) + std::to_string(sw) + ":" +
                        std::to_string(tw);
        tokens.push_back(Token{Token::Type::Operator, s, 9, false, true});
        p = endBracket;  // loop's ++p moves past ']'
      } else {
        // An intermediate cast ("zext[64](...)", no source width) that should
        // have been rewritten away before rendering (see mStr). Skipping just
        // the 's'/'z' used to leave "ext[..." behind and die on the 'e'.
        if (Ok) {
          *Ok = false;
          return;
        }
        llvm::outs() << "[exprToTokens]: Malformed cast in '" << expr << "'\n";
        report_fatal_error("[exprToTokens]: malformed cast", false);
      }
    } else {
      Token::Type t = Token::Type::Unknown;
      int precedence = -1;
      bool rightAssociative = false;
      bool unary = false;
      char c = *p;

      // Comparisons '<=u' (unsigned) and '<=s' (signed), 1 or 0: the
      // piecewise simplifier's threshold tests (see Piecewise.h). Tokens 'U'
      // and 'S', below every other binary operator.
      if (c == '<' && p[1] == '=' && (p[2] == 'u' || p[2] == 's')) {
        tokens.push_back(Token{Token::Type::Operator, p[2] == 'u' ? "U" : "S",
                               1, false, false});
        p += 2;
        continue;
      }

      // Multi-character shift operators '<<' and '>>' (GAMBA notation). A
      // single '<' or '>' (not doubled) is not a valid operator.
      if ((c == '<' || c == '>') && (p + 1)[0] == c) {
        t = Token::Type::Operator;
        precedence = 5;
        const auto s = std::string(2, c);
        tokens.push_back(Token{t, s, precedence, rightAssociative, unary});
        ++p; // consume the second character
        continue;
      }

      switch (c) {
        default:
          // Print the whole expression and the variable names it was meant to
          // be read with: an unknown letter almost always means the two
          // disagree (expression uses more variables than VNames lists).
          if (Ok) {
            *Ok = false;
            return;
          }
          llvm::outs() << "[exprToTokens]: Unkown Token '" << c
                       << "' at offset " << (p - expr.c_str()) << " in '"
                       << expr << "' (variables:";
          if (VNames)
            for (auto &N : *VNames) llvm::outs() << " " << N;
          else
            llvm::outs() << " <none>";
          llvm::outs() << ")\n";
          report_fatal_error("", false);
          break;
        case '(':
          t = Token::Type::LeftParen;
          break;
        case ')':
          t = Token::Type::RightParen;
          break;
        case '*':
          t = Token::Type::Operator;
          precedence = 7;
          break;
        case '>':
          t = Token::Type::Operator;
          precedence = 5;
          break;
        case '<':
          t = Token::Type::Operator;
          precedence = 5;
          break;
        case '#':
          t = Token::Type::Operator;
          precedence = 8;
          break;
        case '/':
          t = Token::Type::Operator;
          precedence = 7;
          break;
        case '%':
          t = Token::Type::Operator;
          precedence = 7;
          break;
        case '&':
          t = Token::Type::Operator;
          precedence = 4;
          break;
        case '|':
          t = Token::Type::Operator;
          precedence = 2;
          break;
        case '^':
          t = Token::Type::Operator;
          precedence = 3;
          break;
        case '+':
          t = Token::Type::Operator;
          precedence = 6;
          break;
        case '~':
          unary = true;
          t = Token::Type::Operator;
          // Increase precendence if last token was unary and ~,! or -
          if (!tokens.empty() && tokens.back().unary) {
            // Calc this one first
            precedence = tokens.back().precedence + 1;
          } else {
            // Keep default
            precedence = 9;
          }
          break;
        case '!':
          unary = true;
          t = Token::Type::Operator;
          // Increase precendence if last token was unary and ~,! or -
          if (!tokens.empty() && tokens.back().unary) {
            // Calc this one first
            precedence = tokens.back().precedence + 1;
          } else {
            // Keep default
            precedence = 9;
          }
          break;
        case '-':
          // If current token is '-'
          // and if it is the first token, or preceded by another operator, or
          // left-paren,
          if (tokens.empty() || tokens.back().type == Token::Type::Operator ||
              tokens.back().type == Token::Type::LeftParen) {
            // it's unary '-'
            // note#1 : 'm' is a special operator name for unary '-'
            // note#2 : It has highest precedence than any of the infix
            // operators
            unary = true;
            c = 'm';
            t = Token::Type::Operator;

            // Increase precendence if last token was unary and ~,! or -
            if (!tokens.empty() && tokens.back().unary) {
              // Calc this one first
              precedence = tokens.back().precedence + 1;
            } else {
              // Keep default
              precedence = 9;
            }
          } else {
            // otherwise, it's binary '-'
            t = Token::Type::Operator;
            precedence = 6;
          }
          break;
      }
      const auto s = std::string(1, c);
      tokens.push_back(Token{t, s, precedence, rightAssociative, unary});
    }
  }
}

void shuntingYard(const veque::veque<Token> &tokens,
                  veque::veque<Token> &queue) {
  SmallVector<Token, 32> stack;

  // While there are tokens to be read:
  for (auto token : tokens) {
    // Read a token
    switch (token.type) {
      case Token::Type::Number:
        // If the token is a number, then add it to the output queue
        queue.push_back(token);
        break;

      case Token::Type::Operator: {
        // If the token is operator, o1, then:
        const auto o1 = token;

        // while there is an operator token,
        while (!stack.empty()) {
          // o2, at the top of stack, and
          const auto o2 = stack.back();

          // either o1 is left-associative and its precedence is
          // *less than or equal* to that of o2,
          // or o1 if right associative, and has precedence
          // *less than* that of o2,
          if ((!o1.rightAssociative && o1.precedence <= o2.precedence) ||
              (o1.rightAssociative && o1.precedence < o2.precedence)) {
            // then pop o2 off the stack,
            stack.pop_back();
            // onto the output queue;
            queue.push_back(o2);

            continue;
          }

          // @@ otherwise, exit.
          break;
        }

        // push o1 onto the stack.
        stack.push_back(o1);
      } break;

      case Token::Type::LeftParen:
        // If token is left parenthesis, then push it onto the stack
        stack.push_back(token);
        break;

      case Token::Type::RightParen:
        // If token is right parenthesis:
        {
          bool match = false;

          // Until the token at the top of the stack
          // is a left parenthesis,
          while (!stack.empty() &&
                 stack.back().type != Token::Type::LeftParen) {
            // pop operators off the stack
            // onto the output queue.
            queue.push_back(stack.back());
            stack.pop_back();
            match = true;
          }

          if (!match && stack.empty()) {
            // If the stack runs out without finding a left parenthesis,
            // then there are mismatched parentheses.
            printf("RightParen error (%s)\n", token.str.c_str());
            return;
          }

          // Pop the left parenthesis from the stack,
          // but not onto the output queue.
          stack.pop_back();
        }
        break;
      case Token::Type::Variable: {
        queue.push_back(token);
      } break;

      default:
        printf("error (%s)\n", token.str.c_str());
        return;
    }
  }

  // When there are no more tokens to read:
  //   While there are still operator tokens in the stack:
  while (!stack.empty()) {
    // If the operator token on the top of the stack is a parenthesis,
    // then there are mismatched parentheses.
    if (stack.back().type == Token::Type::LeftParen) {
      printf("Mismatched parentheses error\n");
      return;
    }

    // Pop the operator onto the output queue.
    queue.push_back(std::move(stack.back()));
    stack.pop_back();
  }
}

void replace_all(std::string &str, const std::string &from,
                 const std::string &to) {
  size_t start_pos = 0;
  while ((start_pos = str.find(from, start_pos)) != std::string::npos) {
    str.replace(start_pos, from.length(), to);
    start_pos += to.length();
  }
}

void createLLVMReplacement(llvm::Instruction *InsertionPoint,
                           llvm::Type *IntType, std::string &expr,
                           std::vector<std::string> &VNames,
                           llvm::SmallVectorImpl<llvm::Value *> &Variables) {
  // replace ** with p (pow operator is supported by GAMBA)
  replace_all(expr, "**", "#");

  // Parse expressions and create token
  veque::veque<Token> tokens;
  exprToTokens(expr, tokens, true, &VNames);

  // Create deque to parse the operations
  veque::veque<Token> queue;
  shuntingYard(tokens, queue);

  // Create the builder to build
  llvm::IRBuilder<> Builder(InsertionPoint);

  SmallVector<llvm::Value *, 32> stackAP;

  while (!queue.empty()) {
    const auto token = queue.front();
    queue.pop_front();
    switch (token.type) {
      case Token::Type::Variable: {
        auto ArgIndex = token.ArgIndex;

        // Cast variable if needed
        auto Var = Variables[ArgIndex];
        if (Var->getType()->isPointerTy()) {
          // Keep the pointer for now as this can only be a GEP
        } else if (Var->getType() != IntType) {
          // Sign-extend narrow variables (isSigned=true) so the materialized IR
          // matches the original AST, which sign-extends narrow opaque
          // variables. A zero-extend here made the native linear form -- fitted
          // on the {0,1} truth table, which is blind to sign-extension --
          // value-wrong for inputs with the top bit set (e.g. an i8 byte >=
          // 128). verify() cross-checks against the original AST, so a form
          // that relied on zero-extension is rejected rather than emitted.
          if (IntType->isPointerTy()) {
            Var = Builder.CreateIntCast(Variables[ArgIndex],
                                        Type::getInt64Ty(IntType->getContext()),
                                        true, "CastedVar");
          } else {
            Var = Builder.CreateIntCast(Variables[ArgIndex], IntType, true,
                                        "CastedVar");
          }
        }

        stackAP.push_back(Var);
      } break;
      case Token::Type::Number: {
        if (IntType->isPointerTy()) {
          APInt APV(64, token.str, 10);
          auto CI = llvm::ConstantInt::get(
              Type::getInt64Ty(IntType->getContext()), APV);
          stackAP.push_back(CI);
        } else {
          APInt APV(IntType->getIntegerBitWidth(), token.str, 10);
          auto CI = llvm::ConstantInt::get(IntType, APV);
          stackAP.push_back(CI);
        }
      } break;

      case Token::Type::Operator: {
        if (token.unary) {
          // unray operators
          const auto rhsAP = stackAP.back();
          stackAP.pop_back();

          switch (token.str[0]) {
            default:
              printf("Operator error [%s]\n", token.str.c_str());
              exit(0);
              break;
            case 'm':  // Special operator name for unary '-'
              // stackAP.push_back(-rhsAP);
              stackAP.push_back(Builder.CreateNeg(rhsAP));
              break;
            case '~':
              // stackAP.push_back(~rhsAP);
              stackAP.push_back(Builder.CreateNot(rhsAP));
              break;
            case '!': {
              // stackAP.push_back(rhsAP);
              /*
              %4 = icmp ne i32 %3, 0, !dbg !19
              %5 = xor i1 %4, true, !dbg !19
              */
              auto Zero = llvm::ConstantInt::get(rhsAP->getType(), 0);
              auto Cmp = Builder.CreateICmpNE(rhsAP, Zero);
              auto Not = Builder.CreateXor(
                  Cmp, llvm::ConstantInt::getTrue(Builder.getContext()));
              stackAP.push_back(Not);
              break;
            }
            case 's':
            case 'z': {
              // Materializable cast: str is "s<SW>:<TW>" (sext) or
              // "z<SW>:<TW>" (zext). The operand (rhsAP) is the variable as
              // cast to IntType by the Variable case (a ZExt/SEXT of the
              // original narrow value, or the value itself). Recover the
              // original narrow value and emit a real sext/zext to IntType.
              const std::string &s = token.str;
              auto colonPos = s.find(':');
              int sw = 0, tw = 0;
              if (colonPos != std::string::npos) {
                try {
                  sw = std::stoi(s.substr(1, colonPos - 1));
                  tw = std::stoi(s.substr(colonPos + 1));
                } catch (...) {
                  sw = 0;
                  tw = 0;
                }
              }
              llvm::Value *src = rhsAP;
              if (auto *CI = llvm::dyn_cast<llvm::CastInst>(rhsAP))
                src = CI->getOperand(0);
              bool isSext = (s[0] == 's');
              auto *srcTy = src->getType();
              if (srcTy->isIntegerTy() &&
                  srcTy->getIntegerBitWidth() < IntType->getIntegerBitWidth())
                stackAP.push_back(
                    Builder.CreateIntCast(src, IntType, isSext, "CastedVar"));
              else
                stackAP.push_back(
                    isSext ? Builder.CreateSExt(src, IntType)
                           : Builder.CreateZExt(src, IntType));
              break;
            }
          }
        } else {
          // binary operators
          auto rhsAP = stackAP.back();
          stackAP.pop_back();

          auto lhsAP = stackAP.back();
          stackAP.pop_back();

          // Cast if needed
          lhsAP = castIfNeeded(lhsAP, rhsAP, Builder);
          rhsAP = castIfNeeded(rhsAP, lhsAP, Builder);

          if (token.str[0] != '+') {
            // Check if we have a ptr type
            if (lhsAP->getType()->isPointerTy()) {
              // Need to convert it
              lhsAP = Builder.CreatePtrToInt(lhsAP, rhsAP->getType());
            }

            if (rhsAP->getType()->isPointerTy()) {
              rhsAP = Builder.CreatePtrToInt(rhsAP, lhsAP->getType());
            }
          }

          switch (token.str[0]) {
            default:
              printf("Operator error [%s]\n", token.str.c_str());
              exit(0);
              break;
            case '^':
              // stackAP.push_back(lhsAP ^ rhsAP);
              stackAP.push_back(Builder.CreateXor(lhsAP, rhsAP));
              break;
            case '*':
              // stackAP.push_back(lhsAP * rhsAP);
              stackAP.push_back(Builder.CreateMul(lhsAP, rhsAP));
              break;
            case '>':
              // stackAP.push_back(lhsAP >> rhsAP);
              stackAP.push_back(Builder.CreateLShr(lhsAP, rhsAP));
              break;
            case '<':
              // stackAP.push_back(lhsAP << rhsAP);
              stackAP.push_back(Builder.CreateShl(lhsAP, rhsAP));
              break;
            case '#':
              // stackAP.push_back(lhsAP ** rhsAP);
              // Call Pow intrinsics
              {
                auto DblTy = Type::getDoubleTy(lhsAP->getContext());
                auto DlhsAP = Builder.CreateUIToFP(lhsAP, DblTy);
                auto DrhsAP = Builder.CreateUIToFP(rhsAP, DblTy);
                auto Res = Builder.CreateIntrinsic(
                    llvm::Intrinsic::pow, {DblTy, DblTy}, {DlhsAP, DrhsAP});
                auto ResInt = Builder.CreateFPToUI(Res, lhsAP->getType());

                stackAP.push_back(ResInt);
              }
              break;
            case '/':
              // Unsigned division: the MBA ring interprets '/' mod 2^B as an
              // unsigned udiv, so emit udiv (not sdiv).
              stackAP.push_back(Builder.CreateUDiv(lhsAP, rhsAP));
              break;
            case '%':
              // Unsigned remainder: the MBA ring interprets '%' mod 2^B as an
              // unsigned urem, so emit urem (not srem).
              stackAP.push_back(Builder.CreateURem(lhsAP, rhsAP));
              break;
            case '&':
              // stackAP.push_back(lhsAP & rhsAP);
              stackAP.push_back(Builder.CreateAnd(lhsAP, rhsAP));
              break;
            case '|':
              // stackAP.push_back(lhsAP | rhsAP);
              stackAP.push_back(Builder.CreateOr(lhsAP, rhsAP));
              break;
            case '+': {
              // stackAP.push_back(lhsAP + rhsAP);
              if (IntType->isPointerTy()) {
                if (rhsAP->getType()->isPointerTy()) {
                  auto t = rhsAP;
                  rhsAP = lhsAP;
                  lhsAP = t;
                }

                // Must be a GEP
                auto GEP = Builder.CreateGEP(
                    Type::getInt8Ty(IntType->getContext()), lhsAP, rhsAP);
                stackAP.push_back(GEP);
              } else {
                stackAP.push_back(Builder.CreateAdd(lhsAP, rhsAP));
              }
            } break;
            case '-':
              // stackAP.push_back(lhsAP - rhsAP);
              stackAP.push_back(Builder.CreateSub(lhsAP, rhsAP));
              break;
            case 'U':
            case 'S':
              stackAP.push_back(Builder.CreateZExt(
                  token.str[0] == 'U' ? Builder.CreateICmpULE(lhsAP, rhsAP)
                                      : Builder.CreateICmpSLE(lhsAP, rhsAP),
                  lhsAP->getType()));
              break;
          }
        }
      } break;

      default:
        printf("Token error\n");
        exit(0);
    }
  }

  // Replace MBA
  auto &ModV = stackAP.back();
  if (IntType->isPointerTy()) {
    // Keep the Ptr
  } else {
    ModV = castIfNeeded(ModV, InsertionPoint, Builder);
  }
  InsertionPoint->replaceAllUsesWith(ModV);
}

llvm::Function *createLLVMFunction(
    llvm::Module *M, llvm::SmallVectorImpl<llvm::Value *> &Variables,
    std::string &expr, std::vector<std::string> &VNames, llvm::Type *RetType) {
  // Parse expressions and create token
  veque::veque<Token> tokens;
  exprToTokens(expr, tokens, true, &VNames);

  // Create deque to parse the operations
  veque::veque<Token> queue;
  shuntingYard(tokens, queue);

  // Create new function
  std::vector<llvm::Type *> ArgsTy;
  for (int i = 0; i < VNames.size(); i++) {
    ArgsTy.push_back(Variables[i]->getType());
  }

  auto FTy = llvm::FunctionType::get(RetType, ArgsTy, false);
  auto F = llvm::Function::Create(
      FTy, llvm::GlobalValue::LinkageTypes::ExternalLinkage, "MBA_Simp", *M);

  // Create new BB
  auto *BB = llvm::BasicBlock::Create(M->getContext(), "MBA_BB", F);

  // Create the builder to build
  llvm::IRBuilder<> Builder(BB);

  SmallVector<llvm::Value *, 32> stackAP;

  auto IntType = Type::getInt64Ty(M->getContext());

  while (!queue.empty()) {
    const auto token = queue.front();
    queue.pop_front();
    switch (token.type) {
      case Token::Type::Variable: {
        auto ArgIndex = token.ArgIndex;
        stackAP.push_back(F->getArg(ArgIndex));
      } break;
      case Token::Type::Number: {
        APInt APV(IntType->getIntegerBitWidth(), token.str, 10);
        auto CI = llvm::ConstantInt::get(IntType, APV);
        stackAP.push_back(CI);
      } break;

      case Token::Type::Operator: {
        if (token.unary) {
          // unray operators
          const auto rhsAP = stackAP.back();
          stackAP.pop_back();

          switch (token.str[0]) {
            default:
              printf("Operator error [%s]\n", token.str.c_str());
              exit(0);
              break;
            case 'm':  // Special operator name for unary '-'
              // stackAP.push_back(-rhsAP);
              stackAP.push_back(Builder.CreateNeg(rhsAP));
              break;
            case '~':
              // stackAP.push_back(~rhsAP);
              stackAP.push_back(Builder.CreateNot(rhsAP));
              break;
            case '!':
              // stackAP.push_back(!rhsAP);
              /*
              %4 = icmp ne i32 %3, 0, !dbg !19
              %5 = xor i1 %4, true, !dbg !19
              */
              auto Zero = llvm::ConstantInt::get(rhsAP->getType(), 0);
              auto Cmp = Builder.CreateICmpNE(rhsAP, Zero);
              auto Not = Builder.CreateXor(
                  Cmp, llvm::ConstantInt::getTrue(M->getContext()));
              stackAP.push_back(Not);
              break;
          }
        } else {
          // binary operators
          auto rhsAP = stackAP.back();
          stackAP.pop_back();

          auto lhsAP = stackAP.back();
          stackAP.pop_back();

          // Cast if needed
          lhsAP = castIfNeeded(lhsAP, rhsAP, Builder);
          rhsAP = castIfNeeded(rhsAP, lhsAP, Builder);

          if (token.str[0] != '+') {
            // Check if we have a ptr type
            if (lhsAP->getType()->isPointerTy()) {
              // Need to convert it
              lhsAP = Builder.CreatePtrToInt(lhsAP, rhsAP->getType());
            }

            if (rhsAP->getType()->isPointerTy()) {
              rhsAP = Builder.CreatePtrToInt(rhsAP, lhsAP->getType());
            }
          }

          switch (token.str[0]) {
            default:
              printf("Operator error [%s]\n", token.str.c_str());
              exit(0);
              break;
            case '^':
              // stackAP.push_back(lhsAP ^ rhsAP);
              stackAP.push_back(Builder.CreateXor(lhsAP, rhsAP));
              break;
            case '*':
              // stackAP.push_back(lhsAP * rhsAP);
              stackAP.push_back(Builder.CreateMul(lhsAP, rhsAP));
              break;
            case '/':
              // Unsigned division: the MBA ring interprets '/' mod 2^B as an
              // unsigned udiv, so emit udiv (not sdiv).
              stackAP.push_back(Builder.CreateUDiv(lhsAP, rhsAP));
              break;
            case '%':
              // Unsigned remainder: the MBA ring interprets '%' mod 2^B as an
              // unsigned urem, so emit urem (not srem).
              stackAP.push_back(Builder.CreateURem(lhsAP, rhsAP));
              break;
            case '&':
              // stackAP.push_back(lhsAP & rhsAP);
              stackAP.push_back(Builder.CreateAnd(lhsAP, rhsAP));
              break;
            case '>':
              // stackAP.push_back(lhsAP >> rhsAP);
              stackAP.push_back(Builder.CreateLShr(lhsAP, rhsAP));
              break;
            case '<':
              // stackAP.push_back(lhsAP << rhsAP);
              stackAP.push_back(Builder.CreateShl(lhsAP, rhsAP));
              break;
            case '|':
              // stackAP.push_back(lhsAP | rhsAP);
              stackAP.push_back(Builder.CreateOr(lhsAP, rhsAP));
              break;
            case '+': {
              // stackAP.push_back(lhsAP + rhsAP);
              if (lhsAP->getType()->isPointerTy() ||
                  rhsAP->getType()->isPointerTy()) {
                if (rhsAP->getType()->isPointerTy()) {
                  auto t = rhsAP;
                  rhsAP = lhsAP;
                  lhsAP = t;
                }

                // Must be a GEP
                auto GEP = Builder.CreateGEP(
                    Type::getInt8Ty(IntType->getContext()), lhsAP, rhsAP);
                stackAP.push_back(GEP);
              } else {
                stackAP.push_back(Builder.CreateAdd(lhsAP, rhsAP));
              }
            } break;
            case '-':
              // stackAP.push_back(lhsAP - rhsAP);
              stackAP.push_back(Builder.CreateSub(lhsAP, rhsAP));
              break;
            case 'U':
            case 'S':
              stackAP.push_back(Builder.CreateZExt(
                  token.str[0] == 'U' ? Builder.CreateICmpULE(lhsAP, rhsAP)
                                      : Builder.CreateICmpSLE(lhsAP, rhsAP),
                  lhsAP->getType()));
              break;
          }
        }
      } break;

      default:
        printf("Token error\n");
        exit(0);
    }
  }

  // Create return value
  auto &ModV = stackAP.back();

  // cast to return type
  if (ModV->getType() != RetType) {
    if (RetType->isPointerTy()) {
      ModV = Builder.CreateIntToPtr(ModV, RetType);
    } else {
      ModV = Builder.CreateIntCast(ModV, RetType, false, "CastedVar");
    }
  }

  Builder.CreateRet(ModV);

  return F;
}

APInt APIntPow(APInt base, APInt exp) {
  APInt result(base.getBitWidth(), 1);
  for (;;) {
    if ((exp & 1) == 1) result *= base;
    exp = exp.lshr(1);
    if (!exp) break;
    base *= base;
  }

  return result;
}

APInt eval(std::string expr, llvm::SmallVectorImpl<APInt> &par, int BitWidth,
           int *OperationCount, bool *Ok) {
  // Replace variables with values in expression
  for (int i = 0; i < par.size(); i++) {
    std::string var = "X[" + std::to_string(i) + "]";
    // Sign-extend narrow variables to BitWidth so the evaluation matches the
    // original AST (which sign-extends narrow opaque variables). A zero-extend
    // here made the native linear form -- fitted on the {0,1} truth table, which
    // is blind to sign-extension -- value-wrong for inputs with the top bit set
    // (e.g. an i8 byte >= 128), so verify() rejected the correct 3-op form and
    // the tool fell back to a longer algebraic form.
    uint64_t v = par[i].getZExtValue();
    if (par[i].getBitWidth() < BitWidth)
      v = par[i].sext(BitWidth).getZExtValue();
    std::string val = std::to_string(v);

    replace_all(expr, var, val);
  }

  // replace ** with p (pow operator is supported by GAMBA)
  replace_all(expr, "**", "#");

  veque::veque<Token> tokens;
  bool TokOk = true;
  exprToTokens(expr, tokens, false, nullptr, Ok ? &TokOk : nullptr);
  if (Ok) {
    *Ok = TokOk;
    if (!TokOk) return APInt(BitWidth, 0);
  }

  veque::veque<Token> queue;
  shuntingYard(tokens, queue);

  SmallVector<APInt, 32> stackAP;

  int Operations = 0;

  while (!queue.empty()) {
    const auto token = queue.front();
    queue.pop_front();
    switch (token.type) {
      case Token::Type::Number: {
        APInt APV(BitWidth, token.str, 10);
        stackAP.push_back(APV);

      } break;

      case Token::Type::Operator: {
        if (token.unary) {
          // unray operators
          const auto rhsAP = stackAP.back();
          stackAP.pop_back();

          switch (token.str[0]) {
            default:
              printf("1 Operator error [%s]\n", token.str.c_str());
              exit(0);
              break;
            case 'm':  // Special operator name for unary '-'
              stackAP.push_back(-rhsAP);

              break;
            case '~':
              stackAP.push_back(~rhsAP);

              break;
            case '!':
              stackAP.push_back(APInt(BitWidth, !rhsAP.getZExtValue()));
              // printf("! operator not implemented\n");
              // exit(-1);
              break;
            case 's':
            case 'z': {
              // Materializable cast: str is "s<SW>:<TW>" (sext) or
              // "z<SW>:<TW>" (zext). Take the low SW bits of the operand and
              // sign/zero-extend to BitWidth. This matches the original AST
              // (which truncates the narrow opaque variable to its type width)
              // for ALL full-width inputs.
              const std::string &s = token.str;
              auto colonPos = s.find(':');
              int sw = 0, tw = 0;
              if (colonPos != std::string::npos) {
                try {
                  sw = std::stoi(s.substr(1, colonPos - 1));
                  tw = std::stoi(s.substr(colonPos + 1));
                } catch (...) {
                  sw = 0;
                  tw = 0;
                }
              }
              if (sw > 0 && sw < BitWidth) {
                APInt truncated = rhsAP.trunc(sw);
                if (s[0] == 's')
                  stackAP.push_back(truncated.sext(BitWidth));
                else
                  stackAP.push_back(truncated.zext(BitWidth));
              } else {
                stackAP.push_back(rhsAP);
              }
              break;
            }
          }
        } else {
          Operations++;

          // binary operators
          const auto rhsAP = stackAP.back();
          stackAP.pop_back();

          const auto lhsAP = stackAP.back();
          stackAP.pop_back();

          switch (token.str[0]) {
            default:
              printf("2 Operator error [%s]\n", token.str.c_str());
              exit(0);
              break;
            case '^':
              stackAP.push_back(lhsAP ^ rhsAP);
              break;
            case '*':
              stackAP.push_back(lhsAP * rhsAP);
              break;
            case '>':
              stackAP.push_back(lhsAP.lshr(rhsAP));
              break;
            case '<':
              stackAP.push_back(lhsAP.shl(rhsAP));
              break;
            case '/':
              // Unsigned semantics (MBA values are mod 2^B); guard div-by-zero.
              stackAP.push_back(
                  rhsAP.isZero() ? APInt(BitWidth, 0) : lhsAP.udiv(rhsAP));
              break;
            case '%':
              // Unsigned remainder; guard div-by-zero.
              stackAP.push_back(
                  rhsAP.isZero() ? APInt(BitWidth, 0) : lhsAP.urem(rhsAP));
              break;
            case '&':
              stackAP.push_back(lhsAP & rhsAP);
              break;
            case '|':
              stackAP.push_back(lhsAP | rhsAP);
              break;
            case '+':
              stackAP.push_back(lhsAP + rhsAP);
              break;
            case '-':
              stackAP.push_back(lhsAP - rhsAP);
              break;
            case 'R':
              stackAP.push_back(lhsAP - rhsAP);
              break;
            case '#':
              stackAP.push_back(APIntPow(lhsAP, rhsAP));
              break;
            case 'U':
              stackAP.push_back(APInt(BitWidth, lhsAP.ule(rhsAP) ? 1 : 0));
              break;
            case 'S':
              stackAP.push_back(APInt(BitWidth, lhsAP.sle(rhsAP) ? 1 : 0));
              break;
          }
        }
      } break;

      default:
        printf("Token error\n");
        exit(0);
    }
  }

  // Set operation count
  if (OperationCount) {
    *OperationCount = Operations;
  }

  return stackAP.back();
}

z3::expr getZ3ExprFromString(z3::context &Z3Ctx, std::string &expr,
                             int BitWidth, std::vector<std::string> &Variables,
                             std::map<std::string, llvm::Type *> &VarTypes,
                             std::map<std::string, z3::expr *> &VarMap) {
  // replace ** with # (pow operator is supported by GAMBA)
  replace_all(expr, "**", "#");

  // Expressions the prover cannot read (e.g. the bit-index variables
  // "x[31]" of the shift handling) used to abort the whole process (an
  // unknown token is a report_fatal_error, other errors exit()). Throwing a
  // z3::exception instead makes every caller abstain ("not proven").
  veque::veque<Token> tokens;
  bool TokOk = true;
  exprToTokens(expr, tokens, true, &Variables, &TokOk);
  if (!TokOk)
    throw z3::exception("[getZ3ExprFromString] unsupported token");

  veque::veque<Token> queue;
  shuntingYard(tokens, queue);

  // Create Variables
  std::map<z3::expr *, llvm::Type *> TyMap;
  for (auto &Var : Variables) {
    if (VarMap.find(Var) != VarMap.end()) {
      // Get Type
      auto VarTy = VarTypes[Var];
      TyMap[VarMap[Var]] = VarTy;
      continue;
    }

    auto expr = Z3Ctx.bv_const(Var.c_str(), BitWidth);
    VarMap[Var] = new z3::expr(expr);
  }

  SmallVector<z3::expr, 32> stackAP;

  while (!queue.empty()) {
    const auto token = queue.front();
    queue.pop_front();

    switch (token.type) {
      case Token::Type::Variable: {
        auto c = token.str.c_str();
        auto expr = VarMap[token.str.c_str()];
        stackAP.push_back(*expr);
      } break;
      case Token::Type::Number: {
        // APInt APV(BitWidth, token.str, 10);
        auto ConstExpr = Z3Ctx.bv_val(token.str.c_str(), BitWidth);
        stackAP.push_back(ConstExpr);
      } break;
      case Token::Type::Operator: {
        if (token.unary) {
          // unray operators
          const auto rhsAP = stackAP.back();
          stackAP.pop_back();

          switch (token.str[0]) {
            default: {
              throw z3::exception("[getZ3ExprFromString] unary operator");
            } break;
            case 'm':  // Special operator name for unary '-'
            {
              auto NegExpr = -rhsAP;
              stackAP.push_back(NegExpr);
            } break;
            case '~': {
              auto CompExpr = ~rhsAP;
              stackAP.push_back(CompExpr);
            } break;
            case '!':
              // stackAP.push_back(rhsAP);
              throw z3::exception("[getZ3ExprFromString] '!' operator");
              break;
          }
        } else {
          // binary operators
          auto rhsAP = stackAP.back();
          stackAP.pop_back();

          auto lhsAP = stackAP.back();
          stackAP.pop_back();

          // Align bitwidth
          int lhsBitWidth = lhsAP.get_sort().bv_size();
          int rhsBitWidth = rhsAP.get_sort().bv_size();
          if (lhsBitWidth != rhsBitWidth) {
            if (lhsBitWidth > rhsBitWidth) {
              auto Sort = rhsAP.get_sort();
              rhsAP = z3::zext(rhsAP, lhsBitWidth - rhsBitWidth);
            } else if (lhsBitWidth < rhsBitWidth) {
              auto Sort = lhsAP.get_sort();
              lhsAP = z3::zext(lhsAP, rhsBitWidth - lhsBitWidth);
            }
          }

          switch (token.str[0]) {
            default: {
              throw z3::exception("[getZ3ExprFromString] binary operator");
            } break;
            case '^': {
              auto XorExpr = lhsAP ^ rhsAP;
              stackAP.push_back(XorExpr);
            } break;
            case '*': {
              auto MulExpr = lhsAP * rhsAP;
              stackAP.push_back(MulExpr);
            } break;
            case '>': {
              auto ShrExpr = z3::lshr(lhsAP, rhsAP);
              stackAP.push_back(ShrExpr);
            } break;
            case '<': {
              auto ShlExpr = z3::shl(lhsAP, rhsAP);
              stackAP.push_back(ShlExpr);
            } break;
            case '#': {
              // power operator
              // NOTE (local patch): upstream (12a7a0f) passes a default-
              // constructed (empty) sort to ubv_to_fpa here, which segfaults
              // inside Z3_mk_fpa_to_fp_unsigned. Use a real FPA sort that can
              // hold BitWidth-bit values: fpa64 for <= 64 bits, otherwise a
              // custom FPA with a full-mantissa width.
              //
              // z3::pw is only defined for Int/Real sorts: applied to the FPA
              // values it threw "Sort mismatch ... (declare-fun ^ (Int Int)
              // Real)" and, uncaught, aborted the whole lift (Civ7
              // 0x14041A490). MBA power is integer exponentiation mod
              // 2^BitWidth, so compute exactly that on the bit-vectors: square-
              // and-multiply for a constant exponent. A symbolic exponent is
              // not modelled - use a fresh unconstrained value, so any
              // equivalence proof involving it fails and the candidate is
              // rejected rather than wrongly accepted.
              uint64_t Exp = 0;
              if (rhsAP.is_numeral_u64(Exp)) {
                z3::expr Result = Z3Ctx.bv_val(1, BitWidth);
                z3::expr Base = lhsAP;
                while (Exp) {
                  if (Exp & 1) Result = Result * Base;
                  Exp >>= 1;
                  if (Exp) Base = Base * Base;
                }
                stackAP.push_back(Result.simplify());
              } else {
                static std::atomic<unsigned> PowCounter{0}; // unique across threads
                std::string Name = "__pow_unmodelled_" +
                                   std::to_string(PowCounter.fetch_add(1));
                stackAP.push_back(Z3Ctx.bv_const(Name.c_str(), BitWidth));
              }
            } break;
            case '/': {
              auto DivExpr = lhsAP / rhsAP;
              stackAP.push_back(DivExpr);
            } break;
            case '%': {
              auto RemExpr = z3::urem(lhsAP, rhsAP);
              stackAP.push_back(RemExpr);
            } break;
            case '&': {
              auto AndExpr = lhsAP & rhsAP;
              stackAP.push_back(AndExpr);
            } break;
            case '|': {
              auto OrExpr = lhsAP | rhsAP;
              stackAP.push_back(OrExpr);
            } break;
            case '+': {
              auto AddExpr = lhsAP + rhsAP;
              stackAP.push_back(AddExpr);
            } break;
            case '-': {
              auto SubExpr = lhsAP - rhsAP;
              stackAP.push_back(SubExpr);
            } break;
            case 'U':
            case 'S': {
              const unsigned W = lhsAP.get_sort().bv_size();
              auto Cmp = token.str[0] == 'U' ? z3::ule(lhsAP, rhsAP)
                                             : z3::sle(lhsAP, rhsAP);
              stackAP.push_back(z3::ite(Cmp, Z3Ctx.bv_val(1, W),
                                        Z3Ctx.bv_val(0, W)));
            } break;
          }
        }
      } break;

      default:
        throw z3::exception("[getZ3ExprFromString] token");
    }
  }

  // Aling bitwidth
  auto &ModV = stackAP.back();
  int ModBitWidth = ModV.get_sort().bv_size();
  if (ModBitWidth > BitWidth) {
    auto Sort = ModV.get_sort();
    ModV = ModV.extract(BitWidth - 1, 0);
  } else if (ModBitWidth < BitWidth) {
    auto Sort = ModV.get_sort();
    ModV = z3::zext(ModV, BitWidth - ModBitWidth);
  }

  return ModV;
}
