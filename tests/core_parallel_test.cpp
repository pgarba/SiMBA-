// simplify() and proveEquivalent() on several threads at once (as an MLIR
// pass manager runs them on functions in parallel): every result must equal
// the single-threaded one, and stdout must work afterwards (simplify()
// silences it while it runs). Meant to be run under ThreadSanitizer too.
#include "simba/Core.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>

using simba::Expr;

namespace {

struct Case {
  const char *name;
  unsigned width;
  simba::Route route;
  bool prove;
  std::function<Expr(simba::ExprBuilder &)> build;
};

std::vector<Case> cases() {
  using simba::Route;
  std::vector<Case> cs;
  auto add = [&](const char *n, unsigned w, Route r, bool p, std::function<Expr(simba::ExprBuilder &)> f) {
    cs.push_back({n, w, r, p, std::move(f)});
  };
  for (unsigned w : {8u, 16u, 32u, 64u}) {
    add("xor_and", w, Route::Auto, false, [](simba::ExprBuilder &b) {
      Expr x = b.variable(0), y = b.variable(1);
      return b.add(b.bitXor(x, y), b.mul(b.constant(2), b.bitAnd(x, y)));
    });
    add("or_and", w, Route::Linear, true, [](simba::ExprBuilder &b) {
      Expr x = b.variable(0), y = b.variable(1);
      return b.add(b.bitOr(x, y), b.bitAnd(x, y));
    });
    add("sub_not", w, Route::Auto, true, [](simba::ExprBuilder &b) {
      Expr x = b.variable(0), y = b.variable(1), z = b.variable(2);
      return b.add(b.add(b.bitXor(x, b.bitNot(b.bitXor(y, z))),
                         b.mul(b.constant(2), b.bitAnd(x, b.bitNot(b.bitXor(y, z))))),
                   b.constant(1));
    });
    add("three_vars", w, Route::Linear, false, [](simba::ExprBuilder &b) {
      Expr x = b.variable(0), y = b.variable(1), z = b.variable(2);
      return b.add(b.sub(b.bitOr(x, y), b.bitAnd(x, y)),
                   b.add(b.mul(b.constant(3), b.bitAnd(z, b.bitNot(z))), b.constant(7)));
    });
  }
  for (unsigned w : {8u, 16u}) {
    add("nonlinear", w, Route::General, false, [](simba::ExprBuilder &b) {
      Expr x = b.variable(0), y = b.variable(1);
      return b.add(b.mul(b.bitAnd(x, y), b.bitOr(x, y)),
                   b.mul(b.bitAnd(x, b.bitNot(y)), b.bitAnd(b.bitNot(x), y)));
    });
    add("nonlinear_auto", w, Route::Auto, true, [](simba::ExprBuilder &b) {
      Expr x = b.variable(0), y = b.variable(1);
      return b.sub(b.mul(b.add(x, y), b.add(x, y)), b.mul(b.mul(b.constant(2), x), y));
    });
  }
  return cs;
}

/// One case: the simplified expression (or the status) and two proofs.
std::string run(const Case &c) {
  simba::ExprBuilder b(c.width);
  Expr in = c.build(b);
  simba::Options o;
  o.route = c.route;
  o.prove = c.prove;
  simba::Result r = simba::simplify(in, o);
  std::string out = std::string(c.name) + "/" + std::to_string(c.width) + ": status " +
                    std::to_string(int(r.status)) + " guarantee " + std::to_string(int(r.guarantee));
  if (r.expr) {
    out += " -> " + r.expr.str();
    out += simba::proveEquivalent(in, r.expr) ? " (proven)" : " (not proven)";
  }
  // A refutation too (a different Z3 verdict on the same thread).
  Expr x = b.variable(0), y = b.variable(1);
  out += simba::proveEquivalent(b.add(x, y), b.sub(x, y)) ? " BAD" : " refuted";
  return out;
}

} // namespace

int main() {
  std::vector<Case> cs = cases();
  std::vector<std::string> expected;
  for (const Case &c : cs)
    expected.push_back(run(c));

  const unsigned kThreads = 8, kRounds = 3;
  std::vector<std::vector<std::string>> got(kThreads, std::vector<std::string>(cs.size()));
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < kThreads; ++t)
    threads.emplace_back([&, t] {
      std::vector<size_t> order(cs.size());
      for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
      std::mt19937 rng(t + 1);
      for (unsigned round = 0; round < kRounds; ++round) {
        std::shuffle(order.begin(), order.end(), rng);
        for (size_t i : order) {
          std::string r = run(cs[i]);
          if (round == 0)
            got[t][i] = r;
          else if (r != got[t][i])
            got[t][i] = "UNSTABLE " + r;
        }
      }
    });
  for (std::thread &th : threads)
    th.join();

  unsigned failures = 0;
  for (unsigned t = 0; t < kThreads; ++t)
    for (size_t i = 0; i < cs.size(); ++i)
      if (got[t][i] != expected[i]) {
        ++failures;
        std::printf("FAIL thread %u: %s\n  expected %s\n", t, got[t][i].c_str(), expected[i].c_str());
      }
  // stdout must be back (simplify() silences it while running).
  std::printf("%zu cases x %u threads x %u rounds, %u failures\n", cs.size(), kThreads, kRounds, failures);
  std::fflush(stdout);
  return failures ? 1 : 0;
}
