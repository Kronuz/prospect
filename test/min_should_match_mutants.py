#!/usr/bin/env python3
"""Revert check for the minimum-match disjunction (prospect/search.hh's disjunction_scorer with
need > 1, prospect/operators.hh's min_should_match): applies one mutant at a time, rebuilds
min_should_match_test and expects it to fail. The headers are restored after each. A survivor,
or a mutant that does not build, is an error.

  min_should_match_mutants.py BUILD_DIR [NAME...]   (nice -n 19 and one build job unless NICE=0 / JOBS=n)
"""

import os
import shutil
import subprocess
import sys

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SEARCH = os.path.join(root, "include/prospect/search.hh")
OPS = os.path.join(root, "include/prospect/operators.hh")

# (name, header, old, new)
MUTANTS = [
    # One subquery counted twice, in each path that counts.
    ("count twice: a probed lazy clause (next/advance)", SEARCH, "held += c->doc() == d;\n", "held += 2 * (c->doc() == d);\n"),
    ("count twice: an essential clause in a window", SEARCH, "held += (own[order[e] * (window / 64) + w] >> (i & 63)) & 1;", "held += 2 * ((own[order[e] * (window / 64) + w] >> (i & 63)) & 1);"),
    ("count twice: a probed clause in a window", SEARCH, "if constexpr (Counted) { held += ch->doc() == d; }", "if constexpr (Counted) { held += 2 * (ch->doc() == d); }"),
    ("count twice: a clause in fill's planes", SEARCH, "for (std::uint64_t carry = one[w], p = 0; carry; ++p) {", "for (std::uint64_t carry = one[w], p = 1; carry; ++p) {"),
    # The tail and the lazy set.
    ("tail: need clauses, not need - 1", SEARCH, "for (std::size_t k = 0; k + 1 < need_; ++k) {", "for (std::size_t k = 0; k < need_ && k < children_.size(); ++k) {"),
    ("tail: a window takes need clauses as non-essential", SEARCH, "			essential = need_ - 1;\n", "			essential = std::min(need_, n);\n"),
    ("window: starts at the tail's first document only", SEARCH, "			if (tail_[i]) { continue; }\n		}\n		if (children_[i]->doc() < window_min)", "			if (!tail_[i]) { continue; }\n		}\n		if (children_[i]->doc() < window_min)"),
    ("lazy: a clause leaving the lazy set stays behind", SEARCH, "			if (children_[i]->doc() < doc_) { children_[i]->advance(doc_); }\n			heap_push", "			heap_push"),
    # Giving up on a document.
    ("next: gives up one probe early", SEARCH, "			if (held + left < need_) { return false; }", "			if (held + left <= need_) { return false; }"),
    ("window: drops a document that can still count", SEARCH, "if (held + essential < need_) { continue; }", "if (held + essential <= need_) { continue; }"),
    ("window: gives up one probe early", SEARCH, "					if (held + e + 1 < need_) {", "					if (held + e + 1 <= need_) {"),
    ("window: keeps a document short of need", SEARCH, "				competes = competes && held >= need_;\n", ""),
    ("window: counts before the probes decide", SEARCH, "				if (competes && count_here) { ++c.count; }", "				if (count_here) { ++c.count; }"),
    ("window: starts only at clauses above the global MaxScore prefix", SEARCH, "for (std::size_t i = Counted ? 0 : global_from; i < n; ++i) {", "for (std::size_t i = global_from; i < n; ++i) {"),
    # A threshold of 0 is none: matches scoring 0 enter a collector with room.
    ("window: a threshold of 0 drops a match scoring 0", SEARCH, "!count_here && now > 0 && sum_upper(score + below[e + 1], n) <= now", "!count_here && sum_upper(score + below[e + 1], n) <= now"),
    ("groups: a threshold of 0 skips a term's groups at boost 0", SEARCH, "if (const double min = c.min_competitive(); min > 0 && bound <= min) { break; }", "if (const double min = c.min_competitive(); bound <= min) { break; }"),
    ("groups: a threshold of 0 skips a term's tail at boost 0", SEARCH, "(c.min_competitive() <= 0 || total_bound_ > c.min_competitive())", "total_bound_ > c.min_competitive()"),
    # What a count cannot reuse from the OR.
    ("fill: marks matches before doc()", SEARCH, "bits[w] |= (greater | equal) & from_mask(base + ordinal_t(w * 64), from);", "bits[w] |= greater | equal;"),
    ("fill: the OR marks lagging clauses' matches before doc()", SEARCH, "bits[w] |= own[w] & from_mask(base + ordinal_t(w * 64), doc_);", "bits[w] |= own[w];"),
    ("seed: the OR's seed with need > 1", SEARCH, "		if (need_ > 1) { return 0.0; }\n		double s = 0.0;", "		double s = 0.0;"),
    ("exact_count: the OR's count with need > 1", SEARCH, "	if (need_ > 1) { co_return std::nullopt; }\n", ""),
    ("fresh: the copy is the OR", SEARCH, "return std::make_unique<disjunction_scorer>(std::move(kids), need_);", "return std::make_unique<disjunction_scorer>(std::move(kids));"),
    ("constructor: need 0 accepted", SEARCH, "if (need == 0 || (need > 1 && need > children.size()))", "if (need > 1 && need > children.size())"),
    # The factory.
    ("factory: absent subqueries do not count toward n", OPS, "if (children.size() < need || children.empty()) { return nullptr; }", "need = std::min(need, children.size());\n	if (children.empty()) { return nullptr; }"),
    ("factory: need = n is not the AND", OPS, "if (need == children.size()) { return std::make_unique<conjunction_scorer>", "if (need == children.size() + 1) { return std::make_unique<conjunction_scorer>"),
]


def run(cmd, **kw):
    prefix = [] if os.environ.get("NICE") == "0" else ["nice", "-n", "19"]
    return subprocess.run(prefix + cmd, capture_output=True, text=True, **kw)


def main(build: str) -> int:
    jobs = os.environ.get("JOBS", "1")
    only = sys.argv[2:]
    originals = {h: open(h).read() for h in (SEARCH, OPS)}
    bad = 0
    try:
        for name, header, old, new in MUTANTS:
            if only and not any(o in name for o in only):
                continue
            original = originals[header]
            if original.count(old) != 1:
                print(f"ERROR   {name}: the text to mutate occurs {original.count(old)} times")
                bad += 1
                continue
            open(header, "w").write(original.replace(old, new))
            built = run(["cmake", "--build", build, "--target", "min_should_match_test", "-j", jobs])
            open(header, "w").write(original)
            if built.returncode:
                print(f"ERROR   {name}: does not build\n{built.stdout[-800:]}{built.stderr[-800:]}")
                bad += 1
                continue
            test = run([os.path.join(build, "min_should_match_test")])
            if test.returncode:
                print(f"caught  {name}: {(test.stderr.strip().splitlines() or ['exit ' + str(test.returncode)])[0][:110]}")
            else:
                print(f"SURVIVED {name}")
                bad += 1
    finally:
        for h, text in originals.items():
            open(h, "w").write(text)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
