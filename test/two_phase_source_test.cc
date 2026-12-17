// The two-phase source_scorer (prospect/operators.hh) against the column scan it replaces, kept
// here verbatim as `scan_source`: for conjunctions of terms with range, prefix and exact sources
// (narrow, wide, empty and all-documents; sorted, random and sparse columns; leads dense, sparse
// and switching between both), the same documents, scores and counts by iteration, advance, count
// and top-k, on one segment and across segments with deleted documents. Also: under a sparse lead
// the source tests only the lead's candidates, which is what makes it two-phase.
#include "prospect/operators.hh"
#include "prospect/search.hh"
#include "prospect/searcher.hh"
#include "prospect/writer.hh"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

static int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); if (++failures > 20) std::exit(1); } \
	} while (0)

using strata::ordinal_t;
namespace p = prospect;

namespace {

// Today's source_scorer before two-phase iteration: a column scan for next and advance.
template <p::slot_values Slot, p::value_source Source>
class scan_source final : public p::scorer {
public:
	scan_source(Slot slot, const Source& source) : slot_(std::move(slot)), source_(&source) {
		const double m = source.max_weight();
		bound_ = m > 0.0 ? m : std::numeric_limits<double>::infinity();
	}
	ordinal_t doc() const noexcept override { return doc_; }
	ordinal_t next() override { return doc_ = (started_ && doc_ == p::no_more_docs ? p::no_more_docs : scan(started_ ? doc_ + 1 : 0)); }
	ordinal_t advance(ordinal_t t) override {
		if (started_ && doc_ >= t) { return doc_; }
		return doc_ = scan(t);
	}
	std::uint64_t cost() const noexcept override { return slot_.count(); }
	double score() override { return source_->weight(std::string_view(slot_.value(doc_))); }
	double max_score(ordinal_t, ordinal_t) override { return bound_; }
	ordinal_t block_end(ordinal_t) override { return p::no_more_docs; }
	double max_score_total() const noexcept override { return bound_; }
	std::size_t score_terms() const noexcept override { return 1; }
	std::unique_ptr<scorer> fresh() const override { return std::make_unique<scan_source>(slot_, *source_); }

private:
	ordinal_t scan(ordinal_t from) {
		started_ = true;
		for (ordinal_t d = slot_.next_present(from); d != p::no_more_docs; d = slot_.next_present(d + 1)) {
			if (source_->accept(std::string_view(slot_.value(d)))) { return d; }
		}
		return p::no_more_docs;
	}

	Slot slot_;
	const Source* source_;
	double bound_;
	ordinal_t doc_ = 0;
	bool started_ = false;
};

// One segment's column: values by ordinal, and the ordinals holding one, ascending. Like a values
// column's cursor, next_present only moves forward.
using column = std::vector<std::optional<std::string>>;
class column_slot {
public:
	explicit column_slot(const column& values) : values_(&values) {}
	column_slot(const column_slot& o) : values_(o.values_) {}
	ordinal_t next_present(ordinal_t from) const {
		at_ = std::max<std::size_t>(at_, from);
		while (at_ < values_->size() && !(*values_)[at_]) { ++at_; }
		return at_ < values_->size() ? ordinal_t(at_) : p::no_more_docs;
	}
	std::string_view value(ordinal_t o) const { return *(*values_)[o]; }
	std::uint64_t count() const { return std::uint64_t(std::count_if(values_->begin(), values_->end(), [](const auto& v) { return v.has_value(); })); }

private:
	const column* values_;
	mutable std::size_t at_ = 0;
};
static_assert(p::slot_values<column_slot>);

// Range over decimal numbers (Xapiand's ValueRangePostingSource), a prefix, and one exact value.
// Each counts its accept calls (single-threaded tests only).
struct source {
	enum kind_t { range, prefix, exact } kind;
	long lo = 0, hi = 0;
	std::string text;
	double bound = 0.0;  // max_weight(): 0 for "not said"
	mutable std::uint64_t accepts = 0;

	static std::optional<long> decode(std::string_view v) {
		if (v.empty() || v.size() > 9) { return std::nullopt; }
		long x = 0;
		for (char ch : v) {
			if (ch < '0' || ch > '9') { return std::nullopt; }
			x = x * 10 + (ch - '0');
		}
		return x;
	}
	bool accept(std::string_view v) const {
		++accepts;
		switch (kind) {
		case range: { const auto x = decode(v); return x && *x >= lo && *x <= hi; }
		case prefix: return v.starts_with(text);
		default: return v == text;
		}
	}
	double weight(std::string_view v) const {
		switch (kind) {
		case range: { const auto x = decode(v); return x ? 1.0 + double(*x - lo) / double(hi - lo + 1) : 0.0; }
		case prefix: return 1.0 + double(v.size() % 7) / 8.0;
		default: return 2.0;
		}
	}
	double max_weight() const { return bound; }
};
static_assert(p::value_source<source>);

using two_phase = p::source_scorer<column_slot, source>;
using reference = scan_source<column_slot, source>;

// Documents by term: "all" every one, "dense" 7 in 8, "mid" 1 in 8, "sparse" 1 in 200, "switch" dense in the
// first half and sparse in the second, "few" a handful. Slots: "time" ascending with the ordinal (a log's
// timestamps), "num" random with a quarter absent and some not numbers, "word" strings for prefixes.
struct segment_data {
	std::string file;
	std::unique_ptr<p::segment> seg;
	column time, num, word;
	std::uint64_t first_docid = 0;
	strata::deleted_bits deleted;
	const p::inverted_plugin::reader& rd() const { return seg->get<p::inverted_plugin>(); }
};

std::unique_ptr<segment_data> make_segment(std::mt19937_64& rng, std::uint64_t first_docid, std::size_t n, long time0, bool deletes) {
	auto s = std::make_unique<segment_data>();
	s->first_docid = first_docid;
	p::segment_writer w;
	static const std::uint32_t pos1[] = {1};
	const std::vector<std::string> words = {"apple", "apricot", "banana", "band", "bandana", "cherry", "ap", ""};
	for (std::size_t i = 0; i < n; ++i) {
		std::vector<std::string> terms = {"all"};
		if (rng() % 8 != 0) { terms.push_back("dense"); }
		if (rng() % 8 == 0) { terms.push_back("mid"); }
		if (rng() % 200 == 0) { terms.push_back("sparse"); }
		if (i < n / 2 ? rng() % 8 != 0 : rng() % 100 == 0) { terms.push_back("switch"); }
		if (i % (n / 5 + 1) == 3) { terms.push_back("few"); }
		std::sort(terms.begin(), terms.end());
		std::vector<p::posting_input> in;
		for (const auto& t : terms) { in.push_back({t, 1, pos1}); }
		w.add(first_docid + i, in, std::uint32_t(terms.size()));
		s->time.push_back(std::to_string(time0 + long(i) * 3 + long(rng() % 3)));
		if (rng() % 4) {
			s->num.push_back(rng() % 30 == 0 ? std::string("x") : std::to_string(rng() % 1000));
		} else {
			s->num.push_back(std::nullopt);
		}
		if (rng() % 5) {
			s->word.push_back(words[rng() % words.size()]);
		} else {
			s->word.push_back(std::nullopt);
		}
	}
	s->file = w.flush({});
	s->seg = std::make_unique<p::segment>(s->file);
	s->deleted = strata::deleted_bits((n + 63) / 64);
	if (deletes) {
		for (std::size_t d = 0; d < n; d += 1 + rng() % 9) { s->deleted.set(d); }
	}
	return s;
}

// A query: terms ANDed with one source over a slot, the source maybe under FILTER's scale(0),
// maybe wrapped live (a deleted document's filter beside the term).
struct query {
	std::vector<std::string> terms;
	const column segment_data::*slot;
	source src;
	bool filter = false;
	bool live_child = false;
	std::string name;
};

// The query on one segment, its source built by Make; null when a term is missing.
template <class Make>
p::scorer_ptr build(const segment_data& s, const query& q, Make make) {
	std::vector<p::scorer_ptr> kids;
	for (const auto& t : q.terms) {
		const auto info = s.rd().term(0, t);
		if (!info) { return nullptr; }
		kids.push_back(std::make_unique<p::term_scorer>(s.rd(), *info));
	}
	p::scorer_ptr src = make(column_slot(s.*q.slot), q.src);
	if (q.live_child) { src = std::make_unique<p::live_scorer>(std::move(src), s.deleted); }
	if (q.filter) { src = std::make_unique<p::scale_scorer>(std::move(src), 0.0); }
	kids.push_back(std::move(src));
	return std::make_unique<p::conjunction_scorer>(std::move(kids));
}
const auto make_two_phase = [](column_slot slot, const source& src) -> p::scorer_ptr { return std::make_unique<two_phase>(std::move(slot), src); };
const auto make_reference = [](column_slot slot, const source& src) -> p::scorer_ptr { return std::make_unique<reference>(std::move(slot), src); };

struct listing {
	std::vector<std::pair<ordinal_t, double>> hits;
	bool operator==(const listing&) const = default;
};
listing iterate(p::scorer& s) {
	listing out;
	for (ordinal_t d = s.next(); d != p::no_more_docs; d = s.next()) { out.hits.push_back({d, s.score()}); }
	return out;
}

std::size_t compared = 0, matched = 0;

// Everything one segment answers, both scorers side by side.
void one_segment(const segment_data& s, const query& q, std::mt19937_64& rng) {
	auto a = build(s, q, make_two_phase), b = build(s, q, make_reference);
	if (!a || !b) { return; }
	++compared;
	const listing la = iterate(*a), lb = iterate(*b);
	CHECK(la == lb);
	if (!(la == lb)) { std::fprintf(stderr, "  query %s: %zu against %zu matches\n", q.name.c_str(), la.hits.size(), lb.hits.size()); }
	matched += !lb.hits.empty();
	// advance to random targets, ascending, with next() between
	{
		auto x = build(s, q, make_two_phase), y = build(s, q, make_reference);
		ordinal_t t = 0;
		for (int i = 0; i < 40; ++i) {
			t += ordinal_t(rng() % 97);
			const ordinal_t dx = x->advance(t), dy = y->advance(t);
			CHECK(dx == dy);
			if (dx != dy || dx == p::no_more_docs) { break; }
			CHECK(x->score() == y->score());
			if (rng() % 3 == 0) { CHECK(x->next() == y->next()); }
			t = std::max(t, x->doc());
		}
	}
	CHECK(p::count(*build(s, q, make_two_phase)) == p::count(*build(s, q, make_reference)));
	for (std::size_t k : {1u, 10u, 100u}) {
		for (bool counted : {true, false}) {
			std::uint64_t ca = 0, cb = 0;
			auto x = build(s, q, make_two_phase), y = build(s, q, make_reference);
			const auto ha = p::top_k(*s.seg, *x, k, counted ? &ca : nullptr), hb = p::top_k(*s.seg, *y, k, counted ? &cb : nullptr);
			CHECK(ca == cb);
			CHECK(ha.size() == hb.size());
			for (std::size_t i = 0; i < ha.size() && i < hb.size(); ++i) { CHECK(ha[i].ord == hb[i].ord && ha[i].score == hb[i].score); }
		}
	}
	// fresh copies (a conjunction's copy sums in its cost order, so copies compare with copies)
	auto fa = build(s, q, make_two_phase)->fresh(), fb = build(s, q, make_reference)->fresh();
	CHECK(fa && fb && iterate(*fa) == iterate(*fb));
}

// Across segments, deleted documents skipped: search and search_count.
void across(const std::vector<std::unique_ptr<segment_data>>& segs, const query& q) {
	std::vector<p::segment_snapshot> snap;
	std::map<const p::segment*, const segment_data*> of;
	for (const auto& s : segs) {
		snap.push_back({s->seg.get(), &s->deleted, p::segment_snapshot::unknown_dead, nullptr});
		of[s->seg.get()] = s.get();
	}
	const p::scorer_builder ba = [&](const p::segment& seg) { return build(*of.at(&seg), q, make_two_phase); };
	const p::scorer_builder bb = [&](const p::segment& seg) { return build(*of.at(&seg), q, make_reference); };
	CHECK(p::search_count(snap, ba) == p::search_count(snap, bb));
	for (std::size_t k : {0u, 1u, 10u, 1000u}) {
		std::uint64_t ca = 0, cb = 0;
		const auto ha = p::search(snap, ba, k, &ca), hb = p::search(snap, bb, k, &cb);
		CHECK(ca == cb);
		CHECK(ha == hb);
	}
}

std::vector<query> queries(long t0, long t1) {
	const long span = t1 - t0;
	struct band {
		long lo, hi;
		const char* name;
	};
	const band bands[] = {
		{t0 + span / 2, t0 + span / 2 + span / 200, "narrow"},
		{t0 + span / 20, t0 + span - span / 20, "wide"},
		{t0 + span / 3, t0 + span / 4, "empty"},
		{t1 + 10, t1 + 1000, "beyond"},
		{0, 999999999, "all"},
		{t0, t0 + span / 10, "head"},
		{t1 - span / 10, t1, "tail"},
	};
	std::vector<query> out;
	const std::vector<std::vector<std::string>> leads = {{"all"}, {"dense"}, {"mid"}, {"sparse"}, {"switch"}, {"few"}, {"dense", "mid"}, {"sparse", "dense"}};
	for (const auto& terms : leads) {
		for (const auto& b : bands) {
			for (int shape = 0; shape < 3; ++shape) {
				query q{terms, &segment_data::time, {source::range, b.lo, b.hi, {}, shape == 2 ? 3.0 : 0.0}, shape == 1, false, {}};
				q.name = terms[0] + (terms.size() > 1 ? "+" + terms[1] : "") + " time " + b.name + " shape " + std::to_string(shape);
				out.push_back(q);
			}
		}
		for (const auto& [lo, hi] : {std::pair{100L, 900L}, {400L, 420L}, {0L, 999L}, {500L, 400L}}) {
			query q{terms, &segment_data::num, {source::range, lo, hi, {}, 0.0}, false, false, {}};
			q.name = terms[0] + " num " + std::to_string(lo) + ".." + std::to_string(hi);
			out.push_back(q);
			q.live_child = true;
			q.name += " live child";
			out.push_back(q);
		}
		for (const char* pre : {"ap", "band", "", "zzz"}) {
			query q{terms, &segment_data::word, {source::prefix, 0, 0, pre, 0.0}, true, false, {}};
			q.name = terms[0] + " prefix '" + pre + "'";
			out.push_back(q);
		}
		for (const char* exact : {"banana", "", "nope"}) {
			query q{terms, &segment_data::word, {source::exact, 0, 0, exact, 2.0}, false, false, {}};
			q.name = terms[0] + " exact '" + exact + "'";
			out.push_back(q);
		}
	}
	return out;
}

// Under a sparse lead the source tests about one value per candidate; the scan tested every
// value up to each match. Under a dense lead and a narrow range it scans (at most the column,
// once) instead of testing each candidate.
void tests_only_candidates() {
	std::mt19937_64 rng(11);
	const std::size_t n = 20000;
	auto s = make_segment(rng, 1, n, 1000, false);
	const long t0 = 1000, t1 = 1000 + long(n) * 3;
	const long mid = (t0 + t1) / 2;
	const std::uint64_t sparse = s->rd().term(0, "sparse")->df;
	// Each query owns the source its scorer points at.
	auto count_accepts = [&](const std::string& lead, long lo, long hi, bool two) {
		query q{{lead}, &segment_data::time, {source::range, lo, hi, {}, 0.0}, false, false, {}};
		auto sc = build(*s, q, two ? make_two_phase : make_reference);
		(void)p::count(*sc);
		return q.src.accepts;
	};
	const std::uint64_t two_sparse = count_accepts("sparse", mid, mid + 300, true), scan_sparse = count_accepts("sparse", mid, mid + 300, false);
	CHECK(two_sparse <= sparse + 1);
	CHECK(scan_sparse > n / 2);
	const std::uint64_t two_dense = count_accepts("dense", mid, mid + 300, true);
	CHECK(two_dense <= n + 64);
	std::printf("accepts: sparse lead %llu (df %llu, scan %llu), dense lead %llu (column %zu)\n", (unsigned long long)two_sparse, (unsigned long long)sparse,
		(unsigned long long)scan_sparse, (unsigned long long)two_dense, n);
}

}  // namespace

int main() {
	std::mt19937_64 rng(2026);
	// One segment, no deletes.
	{
		auto s = make_segment(rng, 1, 6000, 100000, false);
		for (const auto& q : queries(100000, 100000 + 6000 * 3)) { one_segment(*s, q, rng); }
	}
	// Several segments (a small one, one without "few"), deleted documents.
	{
		std::vector<std::unique_ptr<segment_data>> segs;
		std::uint64_t docid = 1;
		long t = 500000;
		for (std::size_t n : {3000u, 40u, 2500u, 1200u}) {
			segs.push_back(make_segment(rng, docid, n, t, true));
			docid += n;
			t += long(n) * 3;
		}
		for (const auto& q : queries(500000, t)) {
			for (const auto& s : segs) {
				one_segment(*s, q, rng);
				query live = q;
				live.live_child = true;
				one_segment(*s, live, rng);
			}
			across(segs, q);
		}
	}
	tests_only_candidates();
	CHECK(compared > 1000);
	CHECK(matched > 300);
	std::printf("two_phase_source: %zu queries compared, %zu with matches, %d failures\n", compared, matched, failures);
	return failures ? 1 : 0;
}
