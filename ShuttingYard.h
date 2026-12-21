#ifndef SHUTTINGYARD_H
#include <map>
#include <string>
#include <vector>

#include <llvm/ADT/SmallVector.h>

#include <z3++.h>

namespace llvm {
class APInt;
class Function;
class Instruction;
class Module;
class Type;
class Value;
}; // namespace llvm

/*
    Get the count of operators
*/
int countOperators(std::string &expr);

// Ok (optional): set to false instead of aborting when expr cannot be
// tokenized; the returned value is then meaningless.
llvm::APInt eval(std::string expr, llvm::SmallVectorImpl<llvm::APInt> &par,
                 int BitWidth, int *OperationCount = nullptr,
                 bool *Ok = nullptr);

// eval() without its compiled form: the values written into the text, which
// is then read. The reference eval() is tested against.
llvm::APInt evalText(std::string expr, llvm::SmallVectorImpl<llvm::APInt> &par,
                     int BitWidth, int *OperationCount = nullptr,
                     bool *Ok = nullptr);

llvm::Function *createLLVMFunction(
    llvm::Module *M, llvm::SmallVectorImpl<llvm::Value *> &Variables,
    std::string &expr, std::vector<std::string> &VNames, llvm::Type *RetType);

void createLLVMReplacement(llvm::Instruction *InsertionPoint,
                           llvm::Type *IntType, std::string &expr,
                           std::vector<std::string> &VNames,
                           llvm::SmallVectorImpl<llvm::Value *> &Variables);

z3::expr getZ3ExprFromString(z3::context &Z3Ctx, std::string &expr,
                             int BitWidth, std::vector<std::string> &Variables,
                             std::map<std::string, llvm::Type *> &VarTypes,
                             std::map<std::string, z3::expr *> &VarMap);

#include "MBA/TreeText.h"

// getZ3ExprFromString on n.toString(), from the tree (the same expression:
// the tree's printed tokens read as the text reader reads them).
z3::expr getZ3ExprFromTree(z3::context &Z3Ctx, const LSiMBA::MBA::Node &n,
                           int BitWidth, std::vector<std::string> &Variables,
                           std::map<std::string, llvm::Type *> &VarTypes,
                           std::map<std::string, z3::expr *> &VarMap);

// getZ3ExprFromString on renderTokens(t), from the tokens.
z3::expr getZ3ExprFromTokens(z3::context &Z3Ctx, const LSiMBA::MBA::Tokens &t,
                             int BitWidth, std::vector<std::string> &Variables,
                             std::map<std::string, llvm::Type *> &VarTypes,
                             std::map<std::string, z3::expr *> &VarMap);

#endif