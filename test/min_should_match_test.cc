// The minimum-match disjunction (disjunction_scorer with need > 1, prospect/operators.hh's
// min_should_match) against a brute-force model over random postings: for n from 1 to 64
// subqueries and every m, the documents and their scores (bit for bit: the model sums the
// matching children's scores in the given order, as the scorer does) through next, advance,
// top-k counted and pruned (bulk, and doc-at-a-time under a minimum competitive score), count,
// fresh copies, the bounds, the threshold seeds, and under a conjunction. m = 1 is the OR and
// m = n the AND, compared to conjunction_scorer exactly. A larger corpus spans several windows
// and blocks, where the count skips postings the OR reads.
#include "prospect/operators.hh"
#include "prospect/search.hh"
#include "prospect/writer.hh"

#include "min_should_match_reads.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); if (++failures > 20) std::exit(1); } \
	} while (0)

using strata::no_more_docs;
using strata::ordinal_t;
namespace p = prospect;

namespace {

// --- the segment --------------------------------------------------------------------------------

struct corpus {
	std::size_t docs = 0;
	std::vector<std::string> vocab;
	std::unique_ptr<p::segment> seg;
	std::string file;

	// Zipfian words over vocab_size terms, documents of 1 to max_len words.
	corpus(std::size_t n, std::size_t vocab_size, std::size_t max_len, std::uint64_t seed) : docs(n) {
		std::mt19937_64 rng(seed);
		for (std::size_t i = 0; i < vocab_size; ++i) { vocab.push_back("w" + std::to_string(i)); }
		std::vector<double> weights(vocab_size);
		for (std::size_t i = 0; i < vocab_size; ++i) { weights[i] = 1.0 / std::pow(double(i + 1), 0.9); }
		std::discrete_distribution<std::size_t> pick(weights.begin(), weights.end());
		p::segment_writer w;
		for (std::size_t d = 0; d < n; ++d) {
			std::map<std::size_t, std::vector<std::uint32_t>> positions;
			const std::size_t len = 1 + rng() % max_len;
			for (std::size_t k = 0; k < len; ++k) { positions[pick(rng)].push_back(std::uint32_t(k + 1)); }
			std::vector<p::posting_input> in;
			for (auto& [t, pos] : positions) { in.push_back({vocab[t], std::uint32_t(pos.size()), pos}); }
			w.add(d + 1, in, std::uint32_t(len));
		}
		file = w.flush({});
		seg = std::make_unique<p::segment>(file);
	}
	const p::inverted_plugin::reader& rd() const { return seg->get<p::inverted_plugin>(); }
	p::scorer_ptr term(const std::string& t, double boost = 1.0) const {
		auto info = rd().term(0, t);
		return info ? std::make_unique<p::term_scorer>(rd(), *info, boost) : nullptr;
	}
};

// --- subqueries ---------------------------------------------------------------------------------

// A child: a term, or a small composite over terms, so children of any shape (two-phase-free)
// take part: an AND, a nested OR, a nested minimum match, a term scaled (0 keeps its matches at
// weight 0, so counting cannot read a match off its score).
struct child {
	enum kind { term, and2, or2, two_of_three, scaled } k = term;
	std::vector<std::string> terms;
	double factor = 1.0;
};

p::scorer_ptr build(const corpus& c, const child& ch) {
	std::vector<p::scorer_ptr> kids;
	for (const auto& t : ch.terms) { kids.push_back(c.term(t)); }
	switch (ch.k) {
	case child::term: return std::move(kids[0]);
	case child::scaled: return kids[0] ? std::make_unique<p::scale_scorer>(std::move(kids[0]), ch.factor) : nullptr;
	case child::and2:
		if (!kids[0] || !kids[1]) { return nullptr; }
		return std::make_unique<p::conjunction_scorer>(std::move(kids));
	case child::or2: return p::min_should_match(std::move(kids), 1);
	case child::two_of_three: return p::min_should_match(std::move(kids), 2);
	}
	return nullptr;
}

using result = std::map<ordinal_t, double>;

// A child's documents and scores, read off a scorer of its own.
result read_child(const corpus& c, const child& ch) {
	result out;
	auto s = build(c, ch);
	if (!s) { return out; }
	for (ordinal_t d = s->next(); d != no_more_docs; d = s->next()) { out[d] = s->score(); }
	return out;
}

// The model: documents at least m children hold, scored by the matching children's scores
// summed in the given order.
result model(const std::vector<result>& kids, std::size_t m, std::size_t docs) {
	result out;
	for (ordinal_t d = 0; d < docs; ++d) {
		std::size_t held = 0;
		double sum = 0;
		for (const auto& k : kids) {
			auto it = k.find(d);
			if (it != k.end()) {
				++held;
				sum += it->second;
			}
		}
		if (held >= m && held > 0) { out[d] = sum; }
	}
	return out;
}

struct query {
	std::vector<child> kids;
	std::vector<result> parts;  // each child's documents
	std::size_t m;
};

// The scorer under test: the disjunction itself, every child kept (null children dropped, so m
// counts the present ones; the factory's handling of absent ones is tested apart).
p::scorer_ptr make(const corpus& c, const query& q) {
	std::vector<p::scorer_ptr> kids;
	for (const auto& k : q.kids) {
		if (auto s = build(c, k)) { kids.push_back(std::move(s)); }
	}
	if (kids.empty() || q.m > kids.size()) { return nullptr; }
	return std::make_unique<p::disjunction_scorer>(std::move(kids), q.m);
}

// A wrapper that hides collect_top_k, so the generic loop drives next/score and lowers the
// threshold through set_min_competitive_score (the doc-at-a-time MaxScore and lazy clauses).
p::scorer_ptr doc_at_a_time(p::scorer_ptr s) { return std::make_unique<p::scale_scorer>(std::move(s), 1.0); }

std::vector<std::pair<double, ordinal_t>> ranked(const result& want) {
	std::vector<std::pair<double, ordinal_t>> best;
	for (auto& [d, sc] : want) { best.push_back({-sc, d}); }
	std::sort(best.begin(), best.end());
	return best;
}

void check_top(const corpus& c, const result& want, const std::vector<std::pair<double, ordinal_t>>& best, p::scorer& s, std::size_t k, bool counted) {
	std::uint64_t cnt = 0;
	auto hits = p::top_k(*c.seg, s, k, counted ? &cnt : nullptr);
	if (counted) { CHECK(cnt == want.size()); }
	CHECK(hits.size() == std::min(k, best.size()));
	for (std::size_t i = 0; i < hits.size() && i < best.size(); ++i) {
		CHECK(hits[i].score == -best[i].first);
		CHECK(hits[i].ord == best[i].second);
	}
}

// Every way of reading the scorer against the model.
void check(const corpus& c, const query& q, std::mt19937_64& rng, bool thorough) {
	const result want = model(q.parts, q.m, c.docs);
	auto s = make(c, q);
	if (!s) {
		CHECK(want.empty());
		return;
	}
	// next(): every match in order with its score; the bounds hold for each.
	{
		auto it = want.begin();
		for (ordinal_t d = s->next(); d != no_more_docs; d = s->next(), ++it) {
			CHECK(it != want.end() && d == it->first);
			if (it == want.end() || d != it->first) { break; }
			const double sc = s->score();
			CHECK(sc == it->second);
			CHECK(sc <= p::sum_upper(s->max_score_total(), s->score_terms()));
			CHECK(sc <= p::sum_upper(s->max_score(d, d), s->score_terms()));
			CHECK(sc <= p::sum_upper(s->current_bound(), s->score_terms()));
		}
		CHECK(it == want.end());
		CHECK(s->next() == no_more_docs && s->advance(0) == no_more_docs);
	}
	// A rising threshold between next() and score(), as a parent may set it: the current
	// document keeps its score (the lazy set may change under it), later ones above it all come.
	{
		auto t = make(c, q);
		const double top = t->max_score_total();
		std::size_t step = 0;
		double min = 0;
		result got;
		for (ordinal_t d = t->next(); d != no_more_docs; d = t->next()) {
			min = std::max(min, top * double(++step % 7) / 10.0);
			t->set_min_competitive_score(min);
			const double sc = t->score();
			CHECK(want.count(d) && sc == want.at(d));
			got[d] = sc;
		}
		for (auto& [d, sc] : want) {
			if (sc > min) { CHECK(got.count(d)); }
		}
	}
	// advance(): to random targets, then onward.
	{
		auto a = make(c, q);
		ordinal_t at = 0;
		for (int step = 0; step < 6; ++step) {
			at += ordinal_t(rng() % (c.docs / 4 + 1));
			auto it = want.lower_bound(at);
			const ordinal_t got = a->advance(at);
			CHECK(got == (it == want.end() ? no_more_docs : it->first));
			if (got == no_more_docs) { break; }
			CHECK(a->score() == it->second);
			CHECK(a->advance(0) == got);
			at = got + 1;
		}
	}
	const auto best = ranked(want);
	// top-k: the bulk windows, counted and pruned; and doc at a time under a threshold.
	for (std::size_t k : {1u, 10u, 1000u}) {
		for (bool counted : {false, true}) {
			auto t = make(c, q);
			check_top(c, want, best, *t, k, counted);
			if (counted && k == 10) {
				// Children without fresh copies: the window path counts while it scores.
				std::uint64_t reads = 0;
				std::vector<p::scorer_ptr> kids;
				for (const auto& ch : q.kids) {
					if (auto b = build(c, ch)) { kids.push_back(std::make_unique<p::testing::counting_reads>(std::move(b), reads)); }
				}
				p::disjunction_scorer bare(std::move(kids), q.m);
				check_top(c, want, best, bare, k, counted);
			}
			if (thorough || k == 10) {
				auto u = doc_at_a_time(make(c, q));
				check_top(c, want, best, *u, k, counted);
			}
		}
	}
	// top-k under a floor seed (another segment's k-th, made lower), bulk and doc at a time: the
	// counted window starts at every clause outside the tail, MaxScore prefix included.
	for (std::size_t k : {1u, 10u, 100u}) {
		if (best.size() < k) { continue; }
		const double kth = -best[k - 1].first;
		for (double floor : {kth * 0.5, std::nextafter(kth, 0.0)}) {
			if (!(floor > 0)) { continue; }
			for (int way = 0; way < 4; ++way) {
				const bool dat = way & 1, counted = way & 2;
				auto t = make(c, q);
				if (dat) { t = doc_at_a_time(std::move(t)); }
				std::uint64_t cnt = 0;
				auto hits = p::top_k(*c.seg, *t, k, counted ? &cnt : nullptr, floor);
				if (counted) { CHECK(cnt == want.size()); }
				CHECK(hits.size() == k);
				for (std::size_t i = 0; i < hits.size() && i < k; ++i) {
					CHECK(hits[i].score == -best[i].first);
					CHECK(hits[i].ord == best[i].second);
				}
			}
		}
	}
	// count(): windows filled by the bit-plane counters; a fresh copy of an advanced scorer.
	{
		auto t = make(c, q);
		CHECK(p::count(*t) == want.size());
		auto f = make(c, q);
		f->advance(ordinal_t(rng() % c.docs));
		auto copy = f->fresh();
		CHECK(copy != nullptr);
		if (copy) { CHECK(p::count(*copy) == want.size()); }
	}
	// fill() from a positioned scorer marks the matches from doc() on, and leaves it on the
	// first match past the window; also after a threshold made lazy clauses lag behind doc().
	for (bool lagging : {false, true}) {
		auto t = make(c, q);
		ordinal_t d = t->advance(ordinal_t(rng() % c.docs));
		if (lagging && d != no_more_docs) {
			t->set_min_competitive_score(t->max_score_total() * 0.6);
			for (int i = 0; i < 3 && d != no_more_docs; ++i) { d = t->next(); }
		}
		if (d != no_more_docs) {
			const ordinal_t base = d & ~ordinal_t(4095), end = base + 4096;
			std::uint64_t bits[64] = {};
			t->fill(base, end, bits);
			std::size_t marked = 0, wanted = 0;
			for (auto w : bits) { marked += std::size_t(std::popcount(w)); }
			for (auto it = want.lower_bound(d); it != want.end() && it->first < end; ++it) {
				++wanted;
				CHECK((bits[(it->first - base) >> 6] >> ((it->first - base) & 63)) & 1);
			}
			CHECK(marked == wanted);
			auto after = want.lower_bound(end);
			if (lagging) {  // under a threshold it stops on a candidate that can compete
				CHECK(t->doc() >= end && (t->doc() == no_more_docs || want.count(t->doc())));
			} else {
				CHECK(t->doc() == (after == want.end() ? no_more_docs : after->first));
			}
		}
	}
	// Seeds: a strict lower bound on the k-th best score, or 0.
	for (std::size_t k : {10u, 100u, 1000u}) {
		auto t = make(c, q);
		const double seed = t->seed(k);
		if (want.size() >= k) {
			CHECK(seed == 0.0 || seed < -best[k - 1].first);
		} else {
			CHECK(seed == 0.0);
		}
	}
	if (!thorough) { return; }
	// Under a conjunction with a common term: leapfrogging advances it.
	{
		std::vector<p::scorer_ptr> both;
		both.push_back(c.term(c.vocab[1]));
		both.push_back(make(c, q));
		p::conjunction_scorer all(std::move(both));
		const result common = read_child(c, {child::term, {c.vocab[1]}});
		auto it = want.begin();
		std::size_t seen = 0;
		for (ordinal_t d = all.next(); d != no_more_docs; d = all.next()) {
			++seen;
			CHECK(common.count(d) && want.count(d));
			if (common.count(d) && want.count(d)) { CHECK(all.score() == common.at(d) + want.at(d)); }
		}
		std::size_t expect = 0;
		for (; it != want.end(); ++it) { expect += common.count(it->first); }
		CHECK(seen == expect);
	}
}

child random_child(std::mt19937_64& rng, const std::vector<std::string>& pool, std::size_t& next_term, bool composite) {
	auto t = [&] { return pool[next_term++ % pool.size()]; };
	child ch;
	switch (composite ? rng() % 8 : 0) {
	case 1: ch.k = child::and2, ch.terms = {t(), t()}; break;
	case 2: ch.k = child::or2, ch.terms = {t(), t()}; break;
	case 3: ch.k = child::two_of_three, ch.terms = {t(), t(), t()}; break;
	case 4: ch.k = child::scaled, ch.terms = {t()}, ch.factor = double(rng() % 3) * 1.5; break;
	default: ch.terms = {t()}; break;
	}
	return ch;
}

// Children over distinct terms (a repeated term would be two clauses, which the model handles
// too, but distinct ones keep counts readable).
std::vector<child> random_children(std::mt19937_64& rng, const corpus& c, std::size_t n, bool composite) {
	std::vector<std::string> pool(c.vocab.begin(), c.vocab.end());
	std::shuffle(pool.begin(), pool.end(), rng);
	std::size_t next_term = 0;
	std::vector<child> out;
	for (std::size_t i = 0; i < n; ++i) { out.push_back(random_child(rng, pool, next_term, composite)); }
	return out;
}

// --- 1. n from 1 to 64, every m -----------------------------------------------------------------

void every_m() {
	corpus c(3000, 400, 30, 7);
	std::mt19937_64 rng(11);
	std::size_t queries = 0;
	for (std::size_t n = 1; n <= 64; ++n) {
		query q;
		q.kids = random_children(rng, c, n, n % 2 == 0);
		for (const auto& k : q.kids) { q.parts.push_back(read_child(c, k)); }
		std::size_t present = 0;
		for (const auto& part : q.parts) { present += !part.empty(); }
		for (std::size_t m = 1; m <= n; ++m) {
			q.m = m;
			check(c, q, rng, n <= 12 || m <= 2 || m + 2 >= n);
			++queries;
			if (failures) {
				std::fprintf(stderr, "  at n=%zu m=%zu present=%zu\n", n, m, present);
				return;
			}
		}
	}
	std::printf("every m: %zu queries, n 1..64\n", queries);
}

// --- 2. m = 1 is the OR, m = n the AND ----------------------------------------------------------

void edges() {
	corpus c(5000, 200, 25, 3);
	std::mt19937_64 rng(5);
	for (int round = 0; round < 40; ++round) {
		const std::size_t n = 2 + rng() % 9;
		auto kids = random_children(rng, c, n, round % 2 == 1);
		auto present = [&] {
			std::vector<p::scorer_ptr> v;
			for (const auto& k : kids) {
				if (auto s = build(c, k)) { v.push_back(std::move(s)); }
			}
			return v;
		};
		const std::size_t have = present().size();
		if (have < 2) { continue; }
		// m = n against the AND: the same documents and the same bits of score.
		p::disjunction_scorer all_of(present(), have);
		p::conjunction_scorer and_(present());
		for (ordinal_t d = and_.next(); ; d = and_.next()) {
			const ordinal_t e = all_of.next();
			CHECK(d == e);
			if (d != e || d == no_more_docs) { break; }
			CHECK(all_of.score() == and_.score());
		}
		// The factory makes m = n the AND, and m = 1 the OR (whose matches the count keeps).
		auto f = p::min_should_match(present(), have);
		CHECK(dynamic_cast<p::conjunction_scorer*>(f.get()) != nullptr);
		auto o = p::min_should_match(present(), 1);
		CHECK(dynamic_cast<p::disjunction_scorer*>(o.get()) != nullptr);
		p::disjunction_scorer or_(present());
		CHECK(p::count(*o) == p::count(or_));
	}
	// Absent subqueries count toward n: more needed than present matches nothing.
	{
		std::vector<p::scorer_ptr> v;
		v.push_back(c.term(c.vocab[0]));
		v.push_back(nullptr);
		v.push_back(c.term(c.vocab[1]));
		CHECK(p::min_should_match(std::move(v), 3) == nullptr);
		std::vector<p::scorer_ptr> w;
		w.push_back(nullptr);
		w.push_back(c.term(c.vocab[2]));
		auto one = p::min_should_match(std::move(w), 0);
		CHECK(dynamic_cast<p::term_scorer*>(one.get()) != nullptr);
		CHECK(p::min_should_match({}, 1) == nullptr);
	}
	// need 0, or above the children's count, is refused.
	for (std::size_t need : {std::size_t(0), std::size_t(3)}) {
		std::vector<p::scorer_ptr> v;
		v.push_back(c.term(c.vocab[0]));
		v.push_back(c.term(c.vocab[1]));
		bool threw = false;
		try { p::disjunction_scorer bad(std::move(v), need); } catch (const std::invalid_argument&) { threw = true; }
		CHECK(threw);
	}
}

// --- 3. several windows and blocks --------------------------------------------------------------

void windows() {
	corpus c(40000, 3000, 40, 19);
	std::mt19937_64 rng(23);
	std::size_t fewer = 0, cases = 0;
	for (std::size_t n : {2u, 3u, 5u, 8u, 16u, 33u}) {
		query q;
		q.kids = random_children(rng, c, n, false);
		for (const auto& k : q.kids) { q.parts.push_back(read_child(c, k)); }
		for (std::size_t m = 1; m <= n; ++m) {
			q.m = m;
			check(c, q, rng, m <= 3);
			if (m == 1) { continue; }
			// Reads at m against the OR's, top 10 and top 1000.
			for (std::size_t k : {10u, 1000u}) {
				std::uint64_t at_m = 0, at_1 = 0;
				auto wrap = [&](std::size_t need, std::uint64_t& reads) {
					std::vector<p::scorer_ptr> kids;
					for (const auto& ch : q.kids) { kids.push_back(std::make_unique<p::testing::counting_reads>(build(c, ch), reads)); }
					return std::make_unique<p::disjunction_scorer>(std::move(kids), need);
				};
				auto a = wrap(m, at_m), b = wrap(1, at_1);
				p::top_k(*c.seg, *a, k);
				p::top_k(*c.seg, *b, k);
				++cases;
				fewer += at_m < at_1;
			}
		}
		if (failures) {
			std::fprintf(stderr, "  at n=%zu\n", n);
			return;
		}
	}
	std::printf("windows: m >= 2 read fewer postings than the OR in %zu of %zu cases\n", fewer, cases);
	CHECK(fewer * 10 >= cases * 9);
}

// Composite children (AND, OR, 2-of-3, scaled) over several windows, where a floor or a full
// collector makes MaxScore prefixes and the counted window's start matters.
void composite_windows() {
	corpus c(30000, 2000, 40, 101);
	std::mt19937_64 rng(202);
	std::size_t queries = 0;
	// An AND costlier than its bound order (the tail) beside a term the floor puts in the MaxScore
	// prefix: the counted window must start at the term, not only above the prefix.
	{
		query q;
		q.kids = {{child::and2, {"w4", "w559"}}, {child::term, {"w1131"}}};
		for (const auto& k : q.kids) { q.parts.push_back(read_child(c, k)); }
		q.m = 2;
		check(c, q, rng, true);
		++queries;
		if (failures) {
			std::fprintf(stderr, "  at composite windows, AND beside a term\n");
			return;
		}
	}
	for (std::size_t n : {2u, 3u, 4u, 5u, 6u, 9u}) {
		for (int rep = 0; rep < 2; ++rep) {
			query q;
			q.kids = random_children(rng, c, n, true);
			for (const auto& k : q.kids) { q.parts.push_back(read_child(c, k)); }
			for (std::size_t m = 1; m <= n; ++m) {
				q.m = m;
				check(c, q, rng, n <= 6 || m <= 2 || m + 1 >= n);
				++queries;
				if (failures) {
					std::fprintf(stderr, "  at composite windows n=%zu m=%zu\n", n, m);
					return;
				}
			}
		}
	}
	std::printf("composite windows: %zu queries\n", queries);
}

// --- 4. matches scoring 0 while the collector is not full ---------------------------------------

// A threshold of 0 is no threshold: a match scoring 0 (boost-0 subqueries) enters a collector
// with room. The minimum match's counted window, with the costliest clause scaled to 0 as its
// tail, and a bare boost-0 term in a reordered segment's groups.
void zero_scores() {
	corpus c(12000, 300, 25, 31);
	std::mt19937_64 rng(37);
	query q;
	q.kids = {{child::scaled, {c.vocab[0]}, 0.0}, {child::scaled, {c.vocab[1]}, 0.0}, {child::term, {c.vocab[40]}}, {child::term, {c.vocab[90]}}};
	for (const auto& k : q.kids) { q.parts.push_back(read_child(c, k)); }
	for (std::size_t m = 1; m <= q.kids.size(); ++m) {
		q.m = m;
		const result want = model(q.parts, m, c.docs);
		const auto best = ranked(want);
		std::size_t zero = 0;
		for (auto& [d, sc] : want) { zero += sc == 0; }
		if (m <= 2) { CHECK(zero > 0); }  // held only by the two scaled clauses
		for (bool counted : {false, true}) {
			auto t = make(c, q);
			check_top(c, want, best, *t, want.size() + 1, counted);
			auto u = doc_at_a_time(make(c, q));
			check_top(c, want, best, *u, want.size() + 1, counted);
		}
		check(c, q, rng, true);
		if (failures) {
			std::fprintf(stderr, "  at zero scores m=%zu\n", m);
			return;
		}
	}
	// A bare term at boost 0 in a reordered segment of several groups (M3t's collect_groups).
	{
		constexpr std::uint32_t count = 20000;
		p::segment_writer w;
		w.permuted = true;
		for (std::uint32_t d = 0; d < count; ++d) {
			std::vector<p::posting_input> in{{"a", 1 + d % 3, {}}};
			w.add(1 + (std::uint64_t(d) * 7919) % count, in, 2 + d % 5);
		}
		const std::string file = w.flush({});
		const p::segment seg(file);
		CHECK(!seg.core().docid_ordered());
		const auto& inv = seg.get<p::inverted_plugin>();
		for (std::size_t k : {std::size_t(10), std::size_t(count)}) {
			for (bool counted : {false, true}) {
				p::term_scorer t(inv, *inv.term(0, "a"), 0.0);
				CHECK(t.postings().groups() > 1);
				std::uint64_t cnt = 0;
				auto hits = p::top_k(seg, t, k, counted ? &cnt : nullptr);
				CHECK(hits.size() == k);
				if (counted) { CHECK(cnt == count); }
			}
		}
	}
	std::puts("zero scores: ok");
}

}  // namespace

int main() {
	every_m();
	edges();
	windows();
	composite_windows();
	zero_scores();
	if (failures) {
		std::fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	std::puts("min_should_match_test: ok");
	return 0;
}
