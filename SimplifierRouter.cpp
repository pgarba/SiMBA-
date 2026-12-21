#include <unordered_map>
// Phase 9: routing between the native SiMBA++ linear simplifier, the GAMBA
// native C++ port (general / nonlinear MBAs) and the vendored Python GAMBA.
// See SimplifierRouter.h for the option semantics.
#include "SimplifierRouter.h"

#include <cctype>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "llvm/Support/CommandLine.h"

#include "CSiMBA.h"
#include "MBA/GeneralSimplifier.h"
#include "MBA/LinearSimplifier.h"
#include "MBA/MultibitSimplifier.h"
#include "MBA/Parser.h"
#include "MBA/TreeText.h"
#include "MBA/Verify.h"
#include "Simplifier.h"

// Existing options defined elsewhere (same category).
extern llvm::cl::OptionCategory SiMBAOpt;
extern llvm::cl::opt<int> MaxVarCount;    // LLVMParser.cpp
extern llvm::cl::opt<int> MinASTSize;     // LLVMParser.cpp
extern llvm::cl::opt<bool> ShouldWalkSubAST; // LLVMParser.cpp
extern llvm::cl::opt<int> timeout;        // Z3Prover.cpp (seconds, Phase 9)
extern llvm::cl::opt<std::string> PythonPath; // Simplifier.cpp
extern llvm::cl::opt<bool> EnableMod;      // Simplifier.cpp

// The --simplifier selection (Phase 9).
llvm::cl::opt<std::string> SimplifierChoice(
    "simplifier", llvm::cl::Optional,
    llvm::cl::desc("MBA simplifier to use: native | general | external | "
                  "msimba | auto (Default auto)"),
    llvm::cl::value_desc("simplifier"), llvm::cl::init("auto"),
    llvm::cl::cat(SiMBAOpt));

// Auto-fallback: when --simplifier=auto and the classified route produces no
// result, try the remaining non-native routes before giving up. This covers
// the case where checkLinear classifies an expression as linear (so auto
// routes it to native) but the native simplifier cannot actually reduce it,
// while msimba/general could. Also exposed to library callers via the
// autoFallback parameter of RouteSimplify / TrySelectedSimplifier and the
// public TryAutoFallback().
llvm::cl::opt<bool> AutoFallback(
    "auto-fallback", llvm::cl::Optional,
    llvm::cl::desc("With --simplifier=auto, fall back to the other routes if "
                  "the classified one produces no result (Default false; "
                  "locally disabled: the general/msimba routes call "
                  "MBA::proveEquivalent, whose Z3 power handling (z3::pw on "
                  "FPA sorts) is incompatible with the bundled Z3 5.0.0 and "
                  "aborts Saturn"),
    llvm::cl::value_desc("auto-fallback"), llvm::cl::init(false),
    llvm::cl::cat(SiMBAOpt));

namespace LSiMBA {

namespace {

// --------------------------------------------------------------- utilities

// The selection of a ScopedSimplifierChoice on this thread, if any.
thread_local const std::string *ThreadChoice = nullptr;

// The selection in effect for this thread: the scoped one, else --simplifier.
const std::string &currentChoice() {
  return ThreadChoice ? *ThreadChoice : SimplifierChoice.getValue();
}

std::string normalizeChoice(const std::string &in) {
  std::string out;
  for (char c : in)
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

// True when the effective selection is `auto` (the fallback only applies in
// auto mode; an explicit --simplifier=X is a single route, no fallback).
bool isAutoMode() { return normalizeChoice(currentChoice()) == "auto"; }

// Quote a single argument for CreateProcess (Windows does not use a shell).
std::string shellQuote(const std::string &s) {
  if (s.find(' ') == std::string::npos && s.find('"') == std::string::npos)
    return s;
  return "\"" + s + "\"";
}

// ---------------------------------------------------------- subprocess run

#ifdef _WIN32
#include <windows.h>

// Spawn `cmdLine`, merge stdout+stderr into `output`, enforce a wall-clock
// timeout in seconds. Returns 0 on normal exit (exitCode set), -1 on spawn
// failure (interpreter not found / bad path), -2 on timeout.
int runExternal(const std::string &cmdLine, int timeoutSec, std::string &output,
                int &exitCode) {
  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof(SECURITY_ATTRIBUTES);
  sa.lpSecurityDescriptor = nullptr;
  sa.bInheritHandle = TRUE;

  HANDLE outRead = nullptr, outWrite = nullptr;
  if (!CreatePipe(&outRead, &outWrite, &sa, 0))
    return -1;

  STARTUPINFOA si;
  ZeroMemory(&si, sizeof(STARTUPINFOA));
  si.cb = sizeof(STARTUPINFOA);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = outWrite;
  si.hStdError = outWrite;
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

  PROCESS_INFORMATION pi;
  ZeroMemory(&pi, sizeof(PROCESS_INFORMATION));

  std::string cmd = cmdLine;
  BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0,
                          nullptr, nullptr, &si, &pi);
  if (!ok) {
    CloseHandle(outRead);
    CloseHandle(outWrite);
    return -1;
  }
  CloseHandle(outWrite);

  std::string out;
  char buf[8192];
  bool finished = false;
  int result = 0;

  int tsec = timeoutSec > 0 ? timeoutSec : 30;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(tsec);

  while (!finished) {
    DWORD status = WaitForSingleObject(outRead, 100);
    if (status == WAIT_OBJECT_0) {
      DWORD got = 0;
      if (ReadFile(outRead, buf, sizeof(buf), &got, nullptr) && got > 0) {
        out.append(buf, got);
      } else {
        finished = true; // EOF / read error
      }
      continue;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      TerminateProcess(pi.hProcess, 1);
      DWORD got = 0;
      while (ReadFile(outRead, buf, sizeof(buf), &got, nullptr) && got > 0)
        out.append(buf, got);
      result = -2;
      break;
    }
  }

  WaitForSingleObject(pi.hProcess, 2000);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  exitCode = static_cast<int>(code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  CloseHandle(outRead);
  output = out;
  return result;
}

#else
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>

// Non-Windows fallback: popen (no in-process timeout; the Python GAMBA
// enforces its own internal timeout).
int runExternal(const std::string &cmdLine, int timeoutSec, std::string &output,
                int &exitCode) {
  (void)timeoutSec;
  if (std::getenv("SATURN_DEBUG_LIMITS"))
    fprintf(stderr, "[limit] external call: %.120s\n", cmdLine.c_str());
  FILE *p = popen(cmdLine.c_str(), "r");
  if (!p)
    return -1;
  char buf[8192];
  std::string out;
  while (fgets(buf, sizeof(buf), p) != nullptr)
    out.append(buf);
  int status = pclose(p);
  exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
  output = out;
  return 0;
}
#endif

// ------------------------------------------------- Python interpreter probe

// The vendored GAMBA scripts require numpy; probe the candidate interpreters
// and cache the first one that can import numpy. Returns "" if none works.
static std::string probePythonWithNumpy();

const std::string &findPythonWithNumpy() {
  // Probed once; a function-local static is initialized thread-safely.
  static const std::string cached = probePythonWithNumpy();
  return cached;
}

static std::string probePythonWithNumpy() {
  std::vector<std::string> candidates;
  std::string pp = PythonPath.getValue();
  if (!pp.empty())
    candidates.push_back(pp);
  candidates.push_back("python");
  candidates.push_back("py");
  // Known interpreter with numpy installed in this environment (last resort).
  candidates.push_back("C:\\Python\\Python312\\python.exe");

  std::string found = "";
  for (const auto &c : candidates) {
    std::string out;
    int code = 0;
    int r = runExternal(shellQuote(c) + " -c \"import numpy\"", 15, out, code);
    if (r == 0 && code == 0) {
      found = c;
      break;
    }
  }
  return found.empty() ? std::string("NONE") : found;
}

// ------------------------------------------------------------- expression info

int getVarCount(const std::string &expr) {
  std::string e = expr;
  return static_cast<int>(LSiMBA::Simplifier::getVariables(e).size());
}

// AST size = node count of the GAMBA parse tree; on parse failure fall back
// to the string length as a proxy.
int getAstSize(const std::string &expr, int bitCount) {
  auto root = LSiMBA::MBA::parse(expr, bitCount, true, false, false);
  if (root != nullptr)
    return root->countNodes();
  return static_cast<int>(expr.size());
}

// ------------------------------------------------------- external GAMBA call

// Invoke the vendored Python GAMBA on the expression.
//   linear   -> external/GAMBA/src/simplify.py
//   nonlinear-> external/GAMBA/src/simplify_general.py
// Returns true if a result was produced (res set). Prints a warning and sets
// fallbackNative when the script or a suitable Python is unavailable.
bool runExternalGamba(const std::string &expr, int bitCount, bool useZ3,
                      std::string &res, bool &fallbackNative) {
  fallbackNative = false;

  bool linear = LSiMBA::MBA::checkLinear(expr, bitCount);
  std::string script =
      linear ? "external/GAMBA/src/simplify.py"
             : "external/GAMBA/src/simplify_general.py";

  if (!std::filesystem::exists(script)) {
    printf("[!] External simplifier script not found: %s - falling back to "
           "native\n",
           script.c_str());
    fallbackNative = true;
    return false;
  }

  const std::string &python = findPythonWithNumpy();
  if (python == "NONE") {
    printf("[!] No Python interpreter with numpy available - falling back to "
           "native\n");
    fallbackNative = true;
    return false;
  }

  std::string cmd = shellQuote(python) + " " + shellQuote(script) + " " +
                    shellQuote(expr) + " -b " + std::to_string(bitCount);
  if (useZ3)
    cmd += " -z";
  if (EnableMod)
    cmd += " -m";

  std::string out;
  int code = 0;
  int r = runExternal(cmd, timeout, out, code);

  if (r == -1) {
    printf("[!] Could not start Python (%s) - falling back to native\n",
           python.c_str());
    fallbackNative = true;
    return false;
  }

  if (r == -2) {
    printf("[!] External simplifier timed out after %ds\n", timeout.getValue());
    return false;
  }

  // Parse the "*** ... simplified to <simpl>" marker line.
  const std::string Marker = "*** ... simplified to ";
  std::string line;
  std::istringstream ss(out);
  while (std::getline(ss, line)) {
    if (line.compare(0, Marker.size(), Marker) == 0) {
      std::string s = line.substr(Marker.size());
      // Strip trailing whitespace/newlines.
      while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
      if (!s.empty()) {
        res = s;
        return true;
      }
    }
  }
  return false;
}

// ------------------------------------------------- walk-sub-ast fallback

std::vector<std::string> splitTopLevelTerms(const std::string &expr) {
  std::vector<std::string> terms;
  int depth = 0;
  std::string cur;
  for (char c : expr) {
    if (c == '(')
      depth++;
    else if (c == ')')
      depth--;
    if (c == '+' && depth == 0) {
      terms.push_back(cur);
      cur.clear();
      continue;
    }
    cur.push_back(c);
  }
  terms.push_back(cur);
  return terms;
}

// Simplify one top-level term with the selected (non-native) simplifier.
bool simplifyOneTerm(const std::string &term, std::string &res, int bitCount,
                     bool useZ3, const std::string &choice) {
  if (choice == "general") {
    int tsec = timeout > 0 ? timeout : 25;
    res = LSiMBA::MBA::simplifyMba(term, bitCount, useZ3, false, -1, tsec);
    return !res.empty();
  }
  bool fallback = false;
  return runExternalGamba(term, bitCount, useZ3, res, fallback);
}

// Fallback: when the full expression cannot be simplified, simplify each
// top-level term (split at top-level '+') separately and recombine. Each term
// is simplified to an equivalent expression, so the recombined sum is
// equivalent as well.
std::string walkTopLevelTerms(const std::string &expr, int bitCount, bool useZ3,
                              const std::string &choice) {
  auto terms = splitTopLevelTerms(expr);
  if (terms.size() < 2)
    return "";

  std::vector<std::string> parts;
  int simplified = 0;
  for (const auto &t : terms) {
    std::string term = LSiMBA::Simplifier::strip(t);
    if (term.empty())
      continue;
    std::string s = "";
    if (simplifyOneTerm(term, s, bitCount, useZ3, choice)) {
      parts.push_back(s);
      simplified++;
    } else {
      parts.push_back(term); // keep the original term
    }
  }
  if (simplified == 0)
    return "";

  std::string res;
  for (size_t i = 0; i < parts.size(); i++) {
    if (i)
      res += "+";
    res += parts[i];
  }
  return res;
}

// ------------------------------------------------------------- core routing

// Returns the effective (non-native) choice for the given expression, or ""
// if the caller should keep its original native path.
std::string effectiveChoice(const std::string &expr, int bitCount) {
  std::string choice = normalizeChoice(currentChoice());

  if (choice == "auto") {
    if (LSiMBA::MBA::checkLinear(expr, bitCount))
      return ""; // linear: keep the existing native path
    if (LSiMBA::MBA::MultibitSimplifier::isSemiLinear(expr))
      return "msimba"; // semi-linear: MSiMBA path (polynomial, 64-bit)
    choice = "general"; // nonlinear: general path
  }

  if (choice == "native" || choice.empty())
    return "";
  if (choice != "general" && choice != "external" && choice != "msimba") {
    printf("[!] Unknown --simplifier value '%s' - falling back to native\n",
           currentChoice().c_str());
    return "";
  }
  return choice;
}

// Applies the --max-var-count / --min-ast-size gates. Returns true if the
// expression should be skipped (and prints the reason).
bool isGatedOut(const std::string &expr, int bitCount) {
  if (MaxVarCount > 0) {
    int vcount = getVarCount(expr);
    if (vcount > MaxVarCount) {
      printf("[!] Skipped: %d variables (max-var-count %d)\n", vcount,
             MaxVarCount.getValue());
      return true;
    }
  }
  if (MinASTSize > 0) {
    int astSize = getAstSize(expr, bitCount);
    if (astSize < MinASTSize) {
      printf("[!] Skipped: AST size %d (min-ast-size %d)\n", astSize,
             MinASTSize.getValue());
      return true;
    }
  }
  return false;
}

// The general (LSiMBA::MBA) simplifier is slow on many large expressions
// (bounded by the per-call timeout, default 30 s). As a PRIMARY route it is
// only feasible at small widths (<=16-bit): above that, most nonlinear
// expressions that the native path solves in milliseconds would be sent to
// the slow general route first. At large widths the general route is still
// available as an AUTO-FALLBACK (TryAutoFallback): it runs only after the
// native path produced no result, so the extra cost is paid only on the
// cases that would otherwise be reported unsolved. Results are fast-check
// verified before being reported (see verifyNonNativeResult).
bool generalFeasibleAt(int bitCount) { return bitCount <= 16; }

// Run a single named non-native route and return its result string (empty if
// the route produced nothing). Does NOT verify the result. Mirrors the
// per-route logic in RouteSimplify / TrySelectedSimplifier so the
// auto-fallback tries exactly the same routes the primary selection would.
std::string runNamedRoute(const std::string &MBA, int bitCount, bool useZ3,
                          const std::string &route) {
  if (route == "msimba")
    return LSiMBA::MBA::MultibitSimplifier::simplify(MBA, bitCount, false);
  if (route == "general") {
    int tsec = timeout > 0 ? timeout : 25;
    std::string res =
        LSiMBA::MBA::simplifyMba(MBA, bitCount, useZ3, false, -1, tsec);
    if (res.empty() && ShouldWalkSubAST)
      res = walkTopLevelTerms(MBA, bitCount, useZ3, "general");
    return res;
  }
  if (route == "external") {
    bool fb = false;
    std::string res;
    if (runExternalGamba(MBA, bitCount, useZ3, res, fb))
      return res;
    if (ShouldWalkSubAST)
      return walkTopLevelTerms(MBA, bitCount, useZ3, "external");
    return "";
  }
  return "";
}

} // namespace

// Verify a non-native result before it is reported as a valid replacement
// (AC2: never trust an unverified result). The fast-check is a random-value
// equivalence check with the GAMBA evaluator (modular 2^bitCount semantics);
// it runs when --fastcheck is on (default). Returns true if the result may
// be reported as SUCCESS, false if it must be reported as INVALID.
bool verifyNonNativeResult(const std::string &orig, const std::string &res,
                           int bitCount, bool fastCheck) {
  if (fastCheck && !LSiMBA::MBA::fastCheckEquivalent(orig, res, bitCount))
    return false;
  return true;
}

ScopedSimplifierChoice::ScopedSimplifierChoice(std::string c)
    : choice(std::move(c)), previous(ThreadChoice) {
  ThreadChoice = &choice;
}

ScopedSimplifierChoice::~ScopedSimplifierChoice() { ThreadChoice = previous; }

bool autoFallbackActive() {
  return isAutoMode() && AutoFallback.getValue();
}

bool autoFallbackEnabled() { return AutoFallback.getValue(); }

bool TryAutoFallback(const std::string &MBA, std::string &SimpMBA,
                     int bitCount, bool useZ3, bool fastCheck,
                     const std::string &skip) {
  // Phase 2: the fallback order depends on varCount (mirrors the direct-path
  // gate). High-varCount (>= 6): the general route's direct single-pass is
  // fast (~ms) and the 2^vars MSiMBA path is a mixed-product dead end, so try
  // general first. Low-varCount: MSiMBA is the fast path for semi-linear/
  // multilinear MBAs (~10ms) while the full general path is slow (up to the
  // per-call timeout at wide bit-widths), so try MSiMBA first.
  std::vector<const char *> order = (getVarCount(MBA) >= 6)
                                        ? std::vector<const char *>{
                                              "general", "msimba", "external"}
                                        : std::vector<const char *>{
                                              "msimba", "general", "external"};
  for (const char *r : order) {
    if (std::string(r) == skip)
      continue;
    // The auto-fallback runs only after the primary/native routes failed,
    // so the general route is tried at every width here (bounded by the
    // per-call timeout and the fast-check verification below).
    std::string res = runNamedRoute(MBA, bitCount, useZ3, r);
    if (res.empty())
      continue;
    // Skip candidates that fail verification so the next route is tried.
    if (fastCheck && !LSiMBA::MBA::fastCheckEquivalent(MBA, res, bitCount))
      continue;
    SimpMBA = res;
    return true;
  }
  return false;
}

RouteResult RouteSimplify(const std::string &MBA, std::string &SimpMBA,
                          int bitCount, bool useZ3, bool fastCheck,
                          bool runParallel, bool checkLinear,
                          bool autoFallback) {
  (void)runParallel;
  (void)checkLinear; // the native path applies these itself

  std::string choice = effectiveChoice(MBA, bitCount);
  if (choice.empty())
    return RouteResult::NATIVE;

  if (isGatedOut(MBA, bitCount))
    return RouteResult::SKIPPED;

  if (choice == "general" && !generalFeasibleAt(bitCount))
    return RouteResult::NATIVE; // infeasible at this width: use the native path

  if (choice == "msimba") {
    // Phase 2: for high-varCount MBAs (>= 6) MSiMBA (2^varCount) is a dead end
    // on mixed products and expensive even when it succeeds, while the direct
    // general path handles them in ~ms. Skip the MSiMBA PRIMARY call and let
    // the (general-first) auto-fallback produce the result, keeping MSiMBA as
    // a last-resort candidate (skip=""). Low-varCount MBAs run MSiMBA as the
    // primary (its natural tool) and exclude it from the fallback (skip).
    bool highVar = getVarCount(MBA) >= 6;
    std::string res;
    if (!highVar)
      res = LSiMBA::MBA::MultibitSimplifier::simplify(MBA, bitCount, false);
    if (res.empty()) {
      if (autoFallback && isAutoMode() &&
          TryAutoFallback(MBA, SimpMBA, bitCount, useZ3, fastCheck,
                          highVar ? "" : "msimba"))
        return RouteResult::SUCCESS;
      return RouteResult::FAILED;
    }
    SimpMBA = res;
    if (!verifyNonNativeResult(MBA, res, bitCount, fastCheck))
      return RouteResult::INVALID;
    // With --prove, verify the result with Z3 (see plans/
    // Z3_PROVE_SEMILINEAR_PLAN.md: Z3 QF_BV times out on the multi-variable
    // cases at any width; the canonical-form check is the fast path that
    // Phase 2 adds).
    if (useZ3 && !LSiMBA::MBA::proveEquivalent(MBA, res, bitCount))
      return RouteResult::INVALID;
    return RouteResult::SUCCESS;
  }

  if (choice == "general") {
    int tsec = timeout > 0 ? timeout : 25;
    std::string res =
        LSiMBA::MBA::simplifyMba(MBA, bitCount, useZ3, false, -1, tsec);
    if (res.empty() && ShouldWalkSubAST)
      res = walkTopLevelTerms(MBA, bitCount, useZ3, "general");
    if (res.empty()) {
      if (autoFallback && isAutoMode() &&
          TryAutoFallback(MBA, SimpMBA, bitCount, useZ3, fastCheck, "general"))
        return RouteResult::SUCCESS;
      return RouteResult::FAILED;
    }
    SimpMBA = res;
    if (!verifyNonNativeResult(MBA, res, bitCount, fastCheck))
      return RouteResult::INVALID;
    return RouteResult::SUCCESS;
  }

  // external
  bool fallback = false;
  if (runExternalGamba(MBA, bitCount, useZ3, SimpMBA, fallback)) {
    if (!verifyNonNativeResult(MBA, SimpMBA, bitCount, fastCheck))
      return RouteResult::INVALID;
    return RouteResult::SUCCESS;
  }
  if (fallback)
    return RouteResult::NATIVE; // Python/script unavailable: use the native path

  if (ShouldWalkSubAST) {
    std::string res = walkTopLevelTerms(MBA, bitCount, useZ3, "external");
    if (!res.empty()) {
      SimpMBA = res;
      if (!verifyNonNativeResult(MBA, res, bitCount, fastCheck))
        return RouteResult::INVALID;
      return RouteResult::SUCCESS;
    }
  }
  if (autoFallback && isAutoMode() &&
      TryAutoFallback(MBA, SimpMBA, bitCount, useZ3, fastCheck, "external"))
    return RouteResult::SUCCESS;
  return RouteResult::FAILED;
}

namespace {
using LSiMBA::MBA::Node;

// getVarCount(expr.toString()), from the tree when the names are ones the
// text scan reads as one variable each.
int getVarCountTree(const Node &expr) {
  std::vector<std::string> names;
  const_cast<Node &>(expr).collectVariables(names);
  for (auto &n : names) {
    bool plain = !n.empty() && std::isalpha(static_cast<unsigned char>(n[0]));
    for (char c : n)
      plain &= std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    if (!plain)
      return getVarCount(const_cast<Node &>(expr).toString());
  }
  return static_cast<int>(names.size());
}

// getAstSize(expr.toString(), bitCount), from the tree.
int getAstSizeTree(const Node &expr, int bitCount) {
  auto root = LSiMBA::MBA::reparse(expr, bitCount, true);
  if (root != nullptr)
    return root->countNodes();
  return static_cast<int>(LSiMBA::MBA::printedLength(expr));
}

std::string effectiveChoiceTree(const Node &expr, int bitCount) {
  std::string choice = normalizeChoice(currentChoice());

  if (choice == "auto") {
    if (LSiMBA::MBA::checkLinear(expr, bitCount))
      return "";
    if (LSiMBA::MBA::MultibitSimplifier::isSemiLinear(expr))
      return "msimba";
    choice = "general";
  }

  if (choice == "native" || choice.empty())
    return "";
  if (choice != "general" && choice != "external" && choice != "msimba") {
    printf("[!] Unknown --simplifier value '%s' - falling back to native\n",
           currentChoice().c_str());
    return "";
  }
  return choice;
}

bool isGatedOutTree(const Node &expr, int bitCount) {
  if (MaxVarCount > 0) {
    int vcount = getVarCountTree(expr);
    if (vcount > MaxVarCount) {
      printf("[!] Skipped: %d variables (max-var-count %d)\n", vcount,
             MaxVarCount.getValue());
      return true;
    }
  }
  if (MinASTSize > 0) {
    int astSize = getAstSizeTree(expr, bitCount);
    if (astSize < MinASTSize) {
      printf("[!] Skipped: AST size %d (min-ast-size %d)\n", astSize,
             MinASTSize.getValue());
      return true;
    }
  }
  return false;
}

// A route's text result as a tree (what parsing it gives), for the routes
// that work on text (Python, the auto-fallback, --walk-sub-ast).
std::shared_ptr<Node> fromText(const std::string &res, int bitCount) {
  return res.empty() ? nullptr : LSiMBA::MBA::parse(res, bitCount);
}
} // namespace

RouteResult RouteSimplifyTree(const std::shared_ptr<MBA::Node> &MBA,
                              std::shared_ptr<MBA::Node> &SimpMBA, int bitCount,
                              bool useZ3, bool fastCheck, bool runParallel,
                              bool autoFallback) {
  (void)runParallel;
  SimpMBA = nullptr;

  std::string choice = effectiveChoiceTree(*MBA, bitCount);
  if (choice.empty())
    return RouteResult::NATIVE;

  if (isGatedOutTree(*MBA, bitCount))
    return RouteResult::SKIPPED;

  if (choice == "general" && !generalFeasibleAt(bitCount))
    return RouteResult::NATIVE;

  // The auto-fallback works on text.
  auto fallback = [&](const std::string &skip) {
    std::string res;
    if (autoFallback && isAutoMode() &&
        TryAutoFallback(MBA->toString(), res, bitCount, useZ3, fastCheck, skip)) {
      SimpMBA = fromText(res, bitCount);
      return true;
    }
    return false;
  };
  auto verified = [&]() {
    if (fastCheck &&
        !LSiMBA::MBA::fastCheckEquivalent(*MBA, *SimpMBA, bitCount))
      return false;
    return true;
  };

  if (choice == "msimba") {
    bool highVar = getVarCountTree(*MBA) >= 6;
    std::shared_ptr<Node> res;
    if (!highVar)
      res = LSiMBA::MBA::MultibitSimplifier::simplify(MBA, bitCount, false);
    if (!res)
      return fallback(highVar ? "" : "msimba") ? RouteResult::SUCCESS
                                               : RouteResult::FAILED;
    SimpMBA = res;
    if (!verified())
      return RouteResult::INVALID;
    if (useZ3 && !LSiMBA::MBA::proveEquivalent(*MBA, *res, bitCount))
      return RouteResult::INVALID;
    return RouteResult::SUCCESS;
  }

  if (choice == "general") {
    int tsec = timeout > 0 ? timeout : 25;
    std::shared_ptr<Node> res =
        LSiMBA::MBA::simplifyMba(MBA, bitCount, useZ3, false, -1, tsec);
    if (!res && ShouldWalkSubAST)
      res = fromText(walkTopLevelTerms(MBA->toString(), bitCount, useZ3, "general"),
                     bitCount);
    if (!res)
      return fallback("general") ? RouteResult::SUCCESS : RouteResult::FAILED;
    SimpMBA = res;
    if (!verified())
      return RouteResult::INVALID;
    return RouteResult::SUCCESS;
  }

  // external: Python takes text.
  std::string text = MBA->toString(), res;
  bool fb = false;
  if (runExternalGamba(text, bitCount, useZ3, res, fb)) {
    SimpMBA = fromText(res, bitCount);
    if (!SimpMBA || !verified())
      return RouteResult::INVALID;
    return RouteResult::SUCCESS;
  }
  if (fb)
    return RouteResult::NATIVE;
  if (ShouldWalkSubAST) {
    std::string w = walkTopLevelTerms(text, bitCount, useZ3, "external");
    if (!w.empty()) {
      SimpMBA = fromText(w, bitCount);
      if (!SimpMBA || !verified())
        return RouteResult::INVALID;
      return RouteResult::SUCCESS;
    }
  }
  return fallback("external") ? RouteResult::SUCCESS : RouteResult::FAILED;
}

static bool TrySelectedSimplifierImpl(const std::string &Expr, std::string &SimpMBA,
                                      int bitWidth, bool useZ3, bool autoFallback);

// The same expression reaches the router again and again: Saturn
// re-optimizes the whole lifted function after every lifted block, and
// SiMBA re-simplifies every candidate each time (on Civ7 VM stubs most of
// the remaining SiMBA time was the general simplifier redoing identical
// work). The result is a function of these inputs - remember it for the
// process. Also makes runs agree: the general route is wall-clock bounded.
bool TrySelectedSimplifier(const std::string &Expr, std::string &SimpMBA,
                           int bitWidth, bool useZ3, bool autoFallback) {
  // Per thread: simplify() may run on several threads at once.
  static thread_local std::unordered_map<std::string, std::pair<bool, std::string>> Memo;
  std::string Key = std::to_string(bitWidth) + (useZ3 ? "z" : "-") +
                    (autoFallback ? "a" : "-") + "|" + Expr;
  auto It = Memo.find(Key);
  if (It != Memo.end()) {
    if (It->second.first) SimpMBA = It->second.second;
    return It->second.first;
  }
  std::string Out = SimpMBA;
  bool R = TrySelectedSimplifierImpl(Expr, Out, bitWidth, useZ3, autoFallback);
  Memo.emplace(std::move(Key), std::make_pair(R, Out));
  if (R) SimpMBA = Out;
  return R;
}

static bool TrySelectedSimplifierImpl(const std::string &Expr, std::string &SimpMBA,
                                      int bitWidth, bool useZ3, bool autoFallback) {
  // The expression string is the candidate DAG rendered as a tree: shared
  // subexpressions are repeated, so its size can explode (a 3 MB string on
  // Civ7 0x1402C30A0, 73 s in checkLinear alone, 212 s of 316 s SiMBA time
  // spent just classifying). No route can simplify such a string; leave it
  // to the native path, which works on the AST itself - exactly what a
  // "linear" classification does. SIMBA_MAX_ROUTED_EXPR overrides the limit.
  static const size_t MaxRoutedExpr = [] {
    const char *E = getenv("SIMBA_MAX_ROUTED_EXPR");
    return E ? (size_t)strtoull(E, nullptr, 10) : (size_t)16384;
  }();
  if (MaxRoutedExpr && Expr.size() > MaxRoutedExpr)
    return false;
  std::string choice = effectiveChoice(Expr, bitWidth);
  if (choice.empty())
    return false;

  if (isGatedOut(Expr, bitWidth))
    return false;

  if (choice == "general" && !generalFeasibleAt(bitWidth))
    return false; // infeasible at this width: fall back to the native path

  if (choice == "msimba") {
    // Phase 2: see RouteSimplify — skip the MSiMBA primary for high-varCount
    // MBAs and let the general-first fallback handle them; MSiMBA stays a
    // last-resort candidate there.
    bool highVar = getVarCount(Expr) >= 6;
    std::string res;
    if (!highVar)
      res = LSiMBA::MBA::MultibitSimplifier::simplify(Expr, bitWidth, false);
    if (res.empty()) {
      // auto-fallback: try the other routes (result left unverified; the
      // caller's verify() step validates it, as for the primary result).
      if (autoFallback && isAutoMode() &&
          TryAutoFallback(Expr, SimpMBA, bitWidth, useZ3, false,
                          highVar ? "" : "msimba"))
        return true;
      return false;
    }
    SimpMBA = res;
    return true;
  }

  if (choice == "general") {
    int tsec = timeout > 0 ? timeout : 25;
    std::string res =
        LSiMBA::MBA::simplifyMba(Expr, bitWidth, useZ3, false, -1, tsec);
    if (res.empty() && ShouldWalkSubAST)
      res = walkTopLevelTerms(Expr, bitWidth, useZ3, "general");
    if (res.empty()) {
      if (autoFallback && isAutoMode() &&
          TryAutoFallback(Expr, SimpMBA, bitWidth, useZ3, false, "general"))
        return true;
      return false;
    }
    SimpMBA = res;
    return true;
  }

  bool fallback = false;
  if (runExternalGamba(Expr, bitWidth, useZ3, SimpMBA, fallback))
    return true;
  if (fallback)
    return false; // use the original native path

  if (ShouldWalkSubAST) {
    std::string res = walkTopLevelTerms(Expr, bitWidth, useZ3, "external");
    if (!res.empty()) {
      SimpMBA = res;
      return true;
    }
  }
  if (autoFallback && isAutoMode() &&
      TryAutoFallback(Expr, SimpMBA, bitWidth, useZ3, false, "external"))
    return true;
  return false;
}

} // namespace LSiMBA
