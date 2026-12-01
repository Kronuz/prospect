/*
 * Copyright (c) 2026 Germán Méndez Bravo (Kronuz)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

// Query evaluation over one segment: weighting, scorers, and collectors.

#pragma once

#include "prospect/reader.hh"
#include "prospect/slice.hh"

#include <algorithm>
#include <array>
#include <optional>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace prospect {

// --- weighting ----------------------------------------------------------------------------------

// Two presets of one weighting, both of the BM25 family (ARCHITECTURE, "One
// implementation per mechanism").
enum class scheme { bm25, bm25_xapian };

// The collection statistics weights read: one segment's, or a snapshot's across segments
// (deleted documents included until a merge drops them, as document frequencies are).
struct statistics {
	std::uint64_t doc_count = 0, total_length = 0;
	statistics() = default;
	statistics(std::uint64_t docs, std::uint64_t length) : doc_count(docs), total_length(length) {}
	statistics(const inverted_plugin::reader& seg) : doc_count(seg.doc_count()), total_length(seg.total_length()) {}  // NOLINT: implicit by design
	double average_length() const noexcept { return doc_count ? double(total_length) / double(doc_count) : 0.0; }
};

// A term's weighting function: score(tf, length) for one scheme.
//   bm25, Lucene's and Tantivy's form (k1 = 1.2, b = 0.75) over one-byte quantized
//     lengths: idf · tf / (tf + k1 · (1 − b + b · len / avglen)),
//     idf = ln(1 + (N − df + 0.5) / (df + 0.5)).
//   bm25_xapian, Xapian's BM25Weight (k1 = 1, k2 = 0, k3 = 1, b = 0.5, min_normlen = 0.5)
//     over exact lengths:
//     idf · (k3 + 1) · wqf / (k3 + wqf) · (k1 + 1) · tf / (K + tf),
//     K = k1 · ((1 − b) + b · max(len / avglen, min_normlen)), idf from (N − df + 0.5) / (df + 0.5).
struct weight {
	scheme kind = scheme::bm25;
	double k1 = 1.2, b = 0.75, min_normlen = 0;
	double idf = 0, avg = 1, inv_avg = 1;  // inv_avg = 1 / avg: one division per score
	// Lucene BM25 scores quantized lengths, as Lucene does: norm_k[code] is k1 * (1 - b + b *
	// decode_length(code) / avg), so a score is one table load and one division.
	std::array<double, 256> norm_k{};

	static weight bm25(const statistics& st, std::uint64_t df, double boost = 1.0) {
		weight w;
		w.idf = boost * std::log(1.0 + (double(st.doc_count) - double(df) + 0.5) / (double(df) + 0.5));
		w.avg = std::max(1.0, st.average_length());
		w.inv_avg = 1.0 / w.avg;
		for (unsigned c = 0; c < 256; ++c) { w.norm_k[c] = w.k1 * (1.0 - w.b + w.b * double(format::decode_length(std::uint8_t(c))) * w.inv_avg); }
		return w;
	}

	static weight bm25_xapian(const statistics& st, std::uint64_t df, std::uint32_t wqf = 1) {
		weight w;
		w.kind = scheme::bm25_xapian;
		w.k1 = 1.0;
		w.b = 0.5;
		w.min_normlen = 0.5;
		double tw = (double(st.doc_count) - double(df) + 0.5) / (double(df) + 0.5);
		if (tw < 2) { tw = tw * 0.5 + 1; }  // Xapian keeps small idf positive
		constexpr double k3 = 1.0;
		w.idf = std::log(tw) * (k3 + 1) * wqf / (k3 + wqf) * (w.k1 + 1);
		w.avg = st.average_length() > 0 ? st.average_length() : 1.0;
		w.inv_avg = 1.0 / w.avg;
		return w;
	}

	// Lucene BM25 by quantized length (segment::norm).
	double by_norm(std::uint32_t tf, std::uint8_t norm) const noexcept {
		return tf ? idf * double(tf) / (double(tf) + norm_k[norm]) : 0.0;
	}

	double operator()(std::uint32_t tf, std::uint32_t length) const noexcept {
		if (tf == 0) { return 0.0; }
		if (kind == scheme::bm25) { return by_norm(tf, format::encode_length(length)); }
		const double normlen = std::max(double(length) * inv_avg, min_normlen);
		const double K = k1 * ((1.0 - b) + b * normlen);
		return idf * double(tf) / (K + double(tf));
	}
};

// --- scorers -----------------------------------------------------------------------------------

struct top_collector;

// An upper bound on the exact sum of n non-negative terms whose floating-point sum is sum:
// summing in another order (as scoring does) can round up to n units in the last place
// further (Lucene's MathUtil.sumUpperBound).
inline double sum_upper(double sum, std::size_t n) noexcept { return sum * (1.0 + double(2 * n) * 0x1p-53); }

// The virtual scorer interface; every implementation satisfies prospect::scorer.
struct scorer {
	virtual ~scorer() = default;
	virtual ordinal_t doc() const noexcept = 0;
	virtual ordinal_t next() = 0;
	virtual ordinal_t advance(ordinal_t target) = 0;
	virtual std::uint64_t cost() const noexcept = 0;
	virtual double score() = 0;
	// An upper bound on score() for documents in [from, upto], from skip data alone; the
	// scorer's position is unchanged.
	virtual double max_score(ordinal_t from, ordinal_t upto) = 0;
	// The last ordinal of the block holding target, or no_more_docs.
	virtual ordinal_t block_end(ordinal_t target) = 0;
	// An upper bound on every score this scorer returns.
	virtual double max_score_total() const noexcept = 0;
	// An upper bound on the number of leaf scores score() adds, in any order (1 for a term).
	// Pure, so a composite cannot inherit a one-leaf margin by forgetting it.
	virtual std::size_t score_terms() const noexcept = 0;
	// Only documents scoring above `s` are wanted from now on; scorers may skip the rest.
	virtual void set_min_competitive_score(double s) { (void)s; }
	// An upper bound on score() for the current document, cheaper than score().
	virtual double current_bound() { return max_score_total(); }
	// The number of matching documents when known without iterating (a term's df).
	// Counting by intersection awaits the slice.
	virtual task::task<std::optional<std::uint64_t>> exact_count(slice sl) {
		(void)sl;
		co_return std::nullopt;
	}
	// Whether every document in the segment matches.
	virtual bool matches_all() const noexcept { return false; }
	// An unpositioned copy for an independent pass (counting), or null when not supported.
	virtual std::unique_ptr<scorer> fresh() const { return nullptr; }
	// Sets bit (d - base) in bits for every match d in [doc(), end), then stops at the
	// first match >= end. The window is at most 4,096 ordinals (bits holds 64 words) and
	// base <= doc().
	virtual void fill(ordinal_t base, ordinal_t end, std::uint64_t* bits) {
		for (ordinal_t d = doc(); d < end; d = next()) { bits[(d - base) >> 6] |= std::uint64_t(1) << ((d - base) & 63); }
	}
	// Like fill, also adding each match's score to acc[d - base].
	virtual void score_window(ordinal_t base, ordinal_t end, double* acc, std::uint64_t* bits) {
		for (ordinal_t d = doc(); d < end; d = next()) {
			acc[d - base] += score();
			bits[(d - base) >> 6] |= std::uint64_t(1) << ((d - base) & 63);
		}
	}
	// Two-phase iteration: approx_next/approx_advance move over a superset of the matches
	// (a phrase's documents holding all its terms) and matches() confirms the current one.
	// Parents leapfrog on approximations and confirm only documents every child agrees on.
	virtual bool two_phase() const noexcept { return false; }
	virtual ordinal_t approx_next() { return next(); }
	virtual ordinal_t approx_advance(ordinal_t target) { return advance(target); }
	virtual bool matches() { return true; }
	// Collects the k best hits itself (bulk scoring), awaiting the slice at window boundaries;
	// false when the generic loop must.
	virtual task::task<bool> collect_top_k(top_collector& c, slice sl) {
		(void)c, (void)sl;
		co_return false;
	}
	// Whether collect_top_k counts apart from scoring, so a threshold seed may prune while counting.
	virtual bool counts_apart() const noexcept { return false; }
	// A strict lower bound on the k-th best score among this segment's matches, from stored
	// threshold seeds (F13); 0 for none. Valid only where every match is live.
	virtual double seed(std::size_t k) { (void)k; return 0.0; }
};

struct hit {
	ordinal_t ord;
	double score;
};

// The threshold one segment's collection hands down once the k-th score is known: the score
// itself, so blocks bounded at it are skipped (a later tie has a larger ordinal, hence a larger
// docid, and never enters). Built with PROSPECT_EXPERIMENT_NO_EQUAL_SKIP, the score just below
// it, as a reordered segment needs (reordering review, P1-R9): the experiment that measures it.
inline double equal_bound(double kth) noexcept {
#ifdef PROSPECT_EXPERIMENT_NO_EQUAL_SKIP
	return std::nextafter(kth, -std::numeric_limits<double>::infinity());
#else
	return kth;
#endif
}

// The best k hits, as Tantivy's TopNComputer keeps them: a buffer of up to 2k hits that,
// when full, keeps its k best (nth_element) and raises the threshold to the k-th best
// score; amortized constant time per hit. One collector may span segments (P6-2,
// begin()): hits keep their segment and ordinal, and ties order by docid, read only when
// two scores tie (within a docid-ordered segment, ordinal order is docid order). A
// reordered segment always goes through begin() (reordering.md D5).
struct top_collector {
	// docs bounds what can arrive (the documents searched), so k never sizes the buffer alone.
	top_collector(std::size_t k, bool counting, std::size_t docs) : k(k), counting(counting) {
		hits.reserve(k >= docs ? docs : std::min(docs, 2 * k + 1));
	}
	// Hits the buffer has room for.
	std::size_t reserved() const noexcept { return hits.capacity(); }
	// Scorers may skip whatever scores at or below this once it is above 0 (0 or below: nothing
	// yet, or a full collector whose k-th scores 0).
	double min_competitive() const noexcept { return min_; }
	// A threshold known before collection starts (another segment's k-th score, made
	// strictly lower so equal scores still enter); no hit at or below it enters.
	void seed(double floor) noexcept { min_ = floor_ = floor; }
	// Whether the current segment is reordered: its hits may arrive in any ordinal order, ties
	// comparing docids.
	bool reordered() const noexcept { return cur_ != none && !segs_[cur_]->core().docid_ordered(); }
	// Room for the segments begin() will name, so collection allocates once.
	void expect_segments(std::size_t n) { segs_.reserve(n); }
	// The following hits are seg's; hits already kept stay (P6-2).
	void begin(const segment& seg) {
		segs_.push_back(&seg);
		cur_ = std::uint32_t(segs_.size() - 1);
		count = 0;
		update_min();
	}
	void collect(ordinal_t d, double score) {
		if (!k) { return; }
		if (cur_ != none) {
			// Review R2: a tie with the k-th enters only with a smaller docid.
			if (floor_ > 0 && score <= floor_) { return; }
			if (full_ && (score < kth_.score || (score == kth_.score && !before_kth(d)))) { return; }
		} else if ((full_ || floor_ > 0) && score <= min_) {
			return;
		}
		hits.push_back({score, d, cur_, 0});
		if (hits.size() >= 2 * k) { truncate(); }
	}
	// The k best of one segment, as ordinals, best first.
	std::vector<hit> finish() {
		if (hits.size() > k) { truncate(); }
		std::sort(hits.begin(), hits.end(), better());
		std::vector<hit> out;
		out.reserve(hits.size());
		for (const auto& e : hits) { out.push_back({e.ord, e.score}); }
		return out;
	}
	// The k best by docid, best first, after begin().
	template <typename DocHit>
	std::vector<DocHit> finish_docs() {
		if (hits.size() > k) { truncate(); }
		std::sort(hits.begin(), hits.end(), better());
		std::vector<DocHit> out;
		out.reserve(hits.size());
		for (const auto& e : hits) { out.push_back({docid(e), e.score}); }
		return out;
	}
	std::size_t k;
	bool counting;           // every match must be counted: no skipping by score
	std::uint64_t count = 0;

private:
	static constexpr std::uint32_t none = ~std::uint32_t(0);
	struct entry {
		double score;
		ordinal_t ord;
		std::uint32_t seg;                // index into segs_, or none
		mutable std::uint64_t docid = 0;  // read once, when a tie first needs it (0: not yet)
	};
	std::uint64_t docid(const entry& e) const {
		if (e.seg == none) { return e.ord; }
		if (!e.docid) { e.docid = segs_[e.seg]->core().docid(e.ord); }
		return e.docid;
	}
	// Best first: by score, then by docid.
	struct order {
		const top_collector* c;
		bool operator()(const entry& a, const entry& b) const {
			if (a.score != b.score) { return a.score > b.score; }
			if (a.seg == b.seg && (a.seg == none || c->segs_[a.seg]->core().docid_ordered())) { return a.ord < b.ord; }
			const auto *sa = c->segs_[a.seg], *sb = c->segs_[b.seg];
			if (sa->core().max_docid() < sb->core().min_docid()) { return true; }  // disjoint ranges: no docid read
			if (sb->core().max_docid() < sa->core().min_docid()) { return false; }
			return c->docid(a) < c->docid(b);
		}
	};
	order better() const { return {this}; }
	// Whether ordinal d of the current segment precedes the k-th hit by docid.
	bool before_kth(ordinal_t d) const {
		if (kth_.seg == cur_ && segs_[cur_]->core().docid_ordered()) { return d < kth_.ord; }
		const segment* s = segs_[cur_];
		if (s->core().max_docid() < kth_docid_) { return true; }
		if (s->core().min_docid() > kth_docid_) { return false; }
		return s->core().docid(d) < kth_docid_;
	}
	void truncate() {
		std::nth_element(hits.begin(), hits.begin() + std::ptrdiff_t(k - 1), hits.end(), better());
		hits.resize(k);
		kth_ = hits[k - 1];
		if (kth_.seg != none) { kth_docid_ = docid(kth_); }
		full_ = true;
		update_min();
	}
	// One segment: later hits have larger ordinals, so a tie never enters. Across segments
	// or in a reordered one: only when every docid of the current segment exceeds the
	// k-th's (review R2).
	void update_min() noexcept {
		if (!full_) { return; }
		if (cur_ == none) {
			min_ = std::max(floor_, equal_bound(kth_.score));
		} else {
			min_ = std::max(floor_, segs_[cur_]->core().min_docid() > kth_docid_ ? kth_.score : std::nextafter(kth_.score, -std::numeric_limits<double>::infinity()));
		}
	}
	std::vector<entry> hits;
	std::vector<const segment*> segs_;
	entry kth_{0, 0, none, 0};
	std::uint64_t kth_docid_ = 0;
	std::uint32_t cur_ = none;
	double min_ = 0, floor_ = 0;
	bool full_ = false;
};

using scorer_ptr = std::unique_ptr<scorer>;

// The leaf scores a sum over `children` adds (see scorer::score_terms).
inline std::size_t terms_total(const std::vector<scorer_ptr>& children) noexcept {
	std::size_t n = 0;
	for (const auto& c : children) { n += c->score_terms(); }
	return n;
}

// The excluded clauses of a negation's top-k over one term (exclusion_scorer::collect_top_k), probed
// only for hits that could enter. Each clause steps forward from where it stands; where a reordered
// segment's groups step back in ordinals, it restarts from a fresh copy.
class exclusion_probe {
public:
	// False when a clause that may restart has no fresh copy.
	bool add(scorer& e, bool restarts) {
		scorer_ptr own;
		if (restarts && !(own = e.fresh())) { return false; }
		cur_.push_back(own ? own.get() : &e);
		base_.push_back(&e), own_.push_back(std::move(own)), started_.push_back(0);
		return true;
	}
	bool excluded(ordinal_t d) {
		if (d < last_) {
			for (std::size_t i = 0; i < cur_.size(); ++i) {
				if (!(own_[i] = base_[i]->fresh())) { throw std::logic_error("prospect: an excluded clause restarts without a copy"); }
				cur_[i] = own_[i].get(), started_[i] = 0;
			}
		}
		last_ = d;
		for (std::size_t i = 0; i < cur_.size(); ++i) {
			scorer& e = *cur_[i];
			if (!started_[i] || e.doc() < d) {
				started_[i] = 1;
				e.advance(d);
			}
			if (e.doc() == d) { return true; }
		}
		return false;
	}

private:
	std::vector<scorer*> base_, cur_;
	std::vector<scorer_ptr> own_;
	std::vector<char> started_;
	ordinal_t last_ = 0;
};

class term_scorer final : public scorer {
public:
	term_scorer(const inverted_plugin::reader& seg, const format::term_info& info, double boost = 1.0)
		: term_scorer(seg, info, weight::bm25(seg, info.df, boost)) {}

	term_scorer(const inverted_plugin::reader& seg, const format::term_info& info, const weight& w) : seg_(&seg), it_(seg, info), weight_(w) {
		// Whole-list bound from the term's competitive pairs.
		for (const auto& p : info.impacts) { total_bound_ = std::max(total_bound_, weight_(p.wdf, format::decode_length(p.length))); }
	}

	ordinal_t doc() const noexcept override { return it_.doc(); }
	ordinal_t next() override { return skip_blocks(it_.next()); }
	ordinal_t advance(ordinal_t t) override { return skip_blocks(it_.advance(t)); }
	ordinal_t approx_next() override { return skip_blocks(it_.next()); }
	ordinal_t approx_advance(ordinal_t t) override { return skip_blocks(it_.advance(t)); }
	std::uint64_t cost() const noexcept override { return it_.cost(); }
	double score() override { return score_now(it_.doc(), it_.wdf()); }
	void set_min_competitive_score(double s) override { min_ = s; }
	ordinal_t block_end(ordinal_t t) override { return it_.block_end(t); }
	double max_score_total() const noexcept override { return total_bound_; }
	std::size_t score_terms() const noexcept override { return 1; }
	task::task<std::optional<std::uint64_t>> exact_count(slice) override { co_return it_.cost(); }  // one segment, no deletes
	bool matches_all() const noexcept override { return it_.cost() == seg_->doc_count(); }
	std::unique_ptr<scorer> fresh() const override { return std::make_unique<term_scorer>(*seg_, it_.info(), weight_); }

	// Bulk top-k: skips groups and blocks that cannot compete, then scores each remaining
	// block in one loop over its decoded postings. Counting leaves this to the generic loop.
	task::task<bool> collect_top_k(top_collector& c, slice sl) override {
		if (c.counting) { co_return false; }
		if (steps_back(c)) { co_return co_await collect_groups(c, sl); }
		window_gate gate;
		for (ordinal_t d = it_.next(); d != no_more_docs; d = it_.doc()) {
			if (gate.due(d)) { co_await sl.checkpoint(); }
			if (!collect_block(c, d)) { break; }
		}
		co_return true;
	}
	// The block at d, unless the threshold skips it; false when no block is left. A plain function,
	// so its locals stay in registers, which a coroutine frame's would not.
	bool collect_block(top_collector& c, ordinal_t d) {
		min_ = c.min_competitive();
		if ((d = skip_blocks(d)) == no_more_docs) { return false; }
		const ordinal_t last = it_.block_end(d);
		it_.for_each_until(last == no_more_docs ? no_more_docs : last + 1,
			[&](ordinal_t ord, std::uint32_t wdf) { take(c, ord, score_of(ord, wdf)); });
		return true;
	}
	// Whether the bulk top-k visits ordinals out of order (a reordered segment's groups).
	bool steps_back(const top_collector& c) const noexcept { return c.reordered() && it_.groups() > 1; }
	// Excluded clauses for the bulk top-k to probe (none: nullptr).
	void probe(exclusion_probe* p) noexcept { probe_ = p; }
	void fill(ordinal_t base, ordinal_t end, std::uint64_t* bits) override { it_.fill(base, end, bits); }

	// M3t, in a reordered segment, where a reordering gathers high bounds into few groups:
	// the tail, then the groups by descending bound, each from a fresh iterator with the
	// per-block skip inside, until a group's bound cannot beat the threshold.
	task::task<bool> collect_groups(top_collector& c, slice sl) {
		auto score_until = [&](postings_iterator& p, ordinal_t end) { p.for_each_until(end, [&](ordinal_t ord, std::uint32_t wdf) { take(c, ord, score_of(ord, wdf)); }); };
		const std::size_t groups = it_.groups();
		if (it_.info().df % format::block && (c.min_competitive() <= 0 || total_bound_ > c.min_competitive())) {
			postings_iterator p(*seg_, it_.info());
			if (p.advance(it_.group_last(groups - 1) + 1) != no_more_docs) { score_until(p, no_more_docs); }
		}
		order_.resize(groups);
		for (std::size_t g = 0; g < groups; ++g) { order_[g] = {group_bound(g), g}; }
		std::sort(order_.begin(), order_.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
		for (const auto& [bound, g] : order_) {
			co_await sl.checkpoint();  // a group is 32 blocks
			if (const double min = c.min_competitive(); min > 0 && bound <= min) { break; }
			postings_iterator p(*seg_, it_.info());
			const ordinal_t last = it_.group_last(g);
			for (ordinal_t d = p.advance(it_.group_first(g)); d != no_more_docs && d <= last; d = p.doc()) {
				const std::size_t b = p.block_index_for(d);
				const ordinal_t block_last = p.block_last(b);
				if (const double min = c.min_competitive(); min > 0 && block_bound(b) <= min) {
					if (p.advance(block_last + 1) == no_more_docs) { break; }
					continue;
				}
				score_until(p, block_last + 1);
			}
		}
		co_return true;
	}

	// The bound of the smallest skip entry covering [from, upto]: its block, its group,
	// or the whole term (Lucene's MaxScoreCache); one memoized evaluation per call.
	double max_score(ordinal_t from, ordinal_t upto) override {
		const std::size_t b = it_.block_index_for(from);
		if (b >= it_.blocks()) { return total_bound_; }  // the tail
		if (it_.block_last(b) >= upto) { return block_bound(b); }
		const std::size_t g = b / 32;
		if (it_.group_last(g) >= upto) { return group_bound(g); }
		return total_bound_;
	}

	// Adds each posting's score in [doc(), end) to acc[d - base] and sets its bit, then
	// stops at the first posting >= end.
	void score_window(ordinal_t base, ordinal_t end, double* acc, std::uint64_t* bits) override {
		it_.for_each_until(end, [&](ordinal_t d, std::uint32_t wdf) {
			const ordinal_t i = d - base;
			acc[i] += score_of(d, wdf);
			bits[i >> 6] |= std::uint64_t(1) << (i & 63);
		});
	}

	postings_iterator& postings() noexcept { return it_; }

	// The larger of the stored pairs' scores under this weight, made strictly lower by more
	// than rounding can move a score (F13).
	double seed(std::size_t k) override {
		const format::seed_pairs* p = it_.seeds(k);
		if (!p) { return 0.0; }
		const bool lucene = weight_.kind == scheme::bm25;
		const double by_code = lucene ? weight_.by_norm(p->code_wdf, p->code) : weight_(p->code_wdf, format::max_length_of(p->code));
		const double exact = lucene ? weight_.by_norm(p->exact_wdf, format::encode_length(p->exact)) : weight_(p->exact_wdf, p->exact);
		return std::max(by_code, exact) * (1.0 - 0x1p-40);
	}

	// Lucene BM25 reads the one-byte norm; Xapian BM25 reads the exact length.
	double score_of(ordinal_t ord, std::uint32_t wdf) const { return score_now(ord, wdf); }
	// score_of at the call site, for the per-posting loops that score one document at a time.
	[[gnu::always_inline]] double score_now(ordinal_t ord, std::uint32_t wdf) const {
		return weight_.kind == scheme::bm25 ? weight_.by_norm(wdf, seg_->norm(ord)) : weight_(wdf, seg_->length(ord));
	}
	const inverted_plugin::reader& seg() const noexcept { return *seg_; }

private:
	// A hit for the collector, unless a probe's excluded clause matches it; a hit at or below the
	// threshold cannot enter, so it is dropped unprobed.
	[[gnu::always_inline]] void take(top_collector& c, ordinal_t ord, double s) {
		if (probe_) {
			const double m = c.min_competitive();
			if ((m > 0 && s <= m) || probe_->excluded(ord)) { return; }
		}
		c.collect(ord, s);
	}
	double bound(std::span<const format::impact> pairs) const {
		double best = 0;
		for (const auto& p : pairs) { best = std::max(best, weight_(p.wdf, format::decode_length(p.length))); }
		return best;
	}
	// Block bounds are cached for one group of 32 blocks at a time.
	double block_bound(std::size_t b) {
		if (b >= it_.blocks()) { return total_bound_; }
		if (b / 32 != cached_group_) {
			cached_group_ = b / 32;
			std::fill(std::begin(block_bounds_), std::end(block_bounds_), -1.0);
		}
		double& v = block_bounds_[b % 32];
		if (v < 0) { v = bound(it_.block_impacts_at(b)); }
		return v;
	}
	double group_bound(std::size_t g) {
		if (group_bounds_.empty()) { group_bounds_.assign(it_.groups(), -1.0); }
		double& b = group_bounds_[g];
		if (b < 0) { b = bound(it_.group_impacts(g)); }
		return b;
	}

	// Moves past groups, then blocks, whose bound cannot beat the minimum competitive score.
	ordinal_t skip_blocks(ordinal_t d) {
		while (min_ > 0 && d != no_more_docs) {
			if (checked_until_ != no_more_docs && d <= checked_until_) { return d; }
			std::size_t g = it_.groups() ? it_.group_of(d) : 0;
			if (g < it_.groups() && group_bound(g) <= min_) {
				// Find the next group that can compete before decoding any blocks.
				while (g < it_.groups() && group_bound(g) <= min_) { ++g; }
				if (g == it_.groups() && total_bound_ <= min_) { return no_more_docs; }
				const ordinal_t to = g < it_.groups() ? it_.group_first(g) : it_.group_last(g - 1) + 1;
				if (to <= d) { corrupt("skip group order"); }  // else the loop never ends
				d = it_.advance(to);
				continue;
			}
			const std::size_t b = it_.block_index_for(d);
			if (b >= it_.blocks()) {
				if (total_bound_ <= min_) { return no_more_docs; }
				checked_until_ = no_more_docs - 1;
				return d;
			}
			if (!it_.any_block_impact(b, [&](const format::impact& p) { return weight_(p.wdf, format::decode_length(p.length)) > min_; })) {
				d = it_.advance(it_.block_last(b) + 1);
				continue;
			}
			checked_until_ = it_.block_last(b);
			return d;
		}
		return d;
	}

	exclusion_probe* probe_ = nullptr;
	const inverted_plugin::reader* seg_;
	postings_iterator it_;
	weight weight_;
	double total_bound_ = 0, min_ = 0;
	ordinal_t checked_until_ = no_more_docs;
	std::vector<double> group_bounds_;
	std::vector<std::pair<double, std::size_t>> order_;  // collect_groups' visiting order
	std::size_t cached_group_ = std::size_t(-1);
	double block_bounds_[32];

};

// Documents every child matches; score = sum.
class conjunction_scorer final : public scorer {
public:
	// Children iterate cheapest first but their scores sum in the given order, so a
	// document scores the same in every segment whatever the terms' frequencies there.
	explicit conjunction_scorer(std::vector<scorer_ptr> children)
		: started_(children.size(), false), window_bounds_(children.size(), 0.0), rank_(children.size()), parts_(children.size()) {
		std::vector<std::size_t> by_cost(children.size());
		for (std::size_t i = 0; i < by_cost.size(); ++i) { by_cost[i] = i; }
		std::stable_sort(by_cost.begin(), by_cost.end(), [&](std::size_t a, std::size_t b) { return children[a]->cost() < children[b]->cost(); });
		for (std::size_t i = 0; i < by_cost.size(); ++i) {
			children_.push_back(std::move(children[by_cost[i]]));
			rank_[i] = by_cost[i];
		}
		for (const auto& c : children_) {
			bound_ += c->max_score_total();
			two_phase_ = two_phase_ || c->two_phase();
			auto* t = dynamic_cast<term_scorer*>(c.get());
			if (t) { terms_.push_back(t); }
		}
		if (terms_.size() != children_.size()) { terms_.clear(); }
	}

	// Whether ANDing window bits costs less than leapfrogging: filling costs about 0.05 ns
	// per posting in a term dense enough for bitset blocks (over a quarter of the
	// documents) and 1.5 ns otherwise; leapfrogging costs about 40 ns per lead posting
	// and other term (measured on the gate VM).
	bool prefer_windows() const {
		const double n = double(terms_[0]->seg().doc_count());
		double fill = 0;
		for (const auto* t : terms_) { fill += double(t->cost()) * (double(t->cost()) * 4 >= n ? 0.05 : 1.5); }
		return fill < double(terms_[0]->cost()) * double(terms_.size() - 1) * 40.0;
	}

	// Counting fast paths for conjunctions of terms: ANDing each term's window bits, or
	// leapfrogging on the postings directly, whichever prefer_windows() estimates cheaper.
	void fill(ordinal_t base, ordinal_t end, std::uint64_t* bits) override {
		if (terms_.empty() || min_ > 0) {
			scorer::fill(base, end, bits);
			return;
		}
		const std::size_t words = std::size_t(end - base + 63) / 64;
		if (prefer_windows()) {
			std::uint64_t all[64], one[64];
			const double share = double(end - base) / double(terms_[0]->seg().doc_count());
			for (std::size_t i = 0; i < terms_.size(); ++i) {
				auto& it = terms_[i]->postings();
				if (it.doc() < base) { it.advance(base); }
				if (i) {
					// Few candidates left (counted only up to where probing stops paying): test
					// each by advancing to it, which a bitset block answers from its words,
					// instead of filling the term's whole window.
					const double limit = double(terms_[i]->cost()) * share / 128;
					std::size_t left = 0;
					for (std::size_t w = 0; limit >= 1 && w < words && double(left) < limit; ++w) { left += std::size_t(std::popcount(all[w])); }
					if (limit >= 1 && double(left) < limit) {
						if (left == 0) { break; }
						for (std::size_t w = 0; w < words; ++w) {
							for (std::uint64_t word = all[w]; word; word &= word - 1) {
								const ordinal_t d = base + ordinal_t(w * 64 + std::size_t(std::countr_zero(word)));
								if (it.advance(d) != d) { all[w] &= ~(std::uint64_t(1) << std::countr_zero(word)); }
							}
						}
						continue;
					}
				}
				std::uint64_t* into = i ? one : all;
				std::fill(into, into + words, 0);
				if (it.doc() < end) { it.fill(base, end, into); }
				if (i) {
					for (std::size_t w = 0; w < words; ++w) { all[w] &= one[w]; }
				}
			}
			for (std::size_t w = 0; w < words; ++w) { bits[w] |= all[w]; }
			doc_ = align(terms_[0]->postings().doc());
			return;
		}
		auto& lead = terms_[0]->postings();
		ordinal_t d = doc_;
		while (d < end) {
			bits[(d - base) >> 6] |= std::uint64_t(1) << ((d - base) & 63);
			d = lead.next();
			for (std::size_t i = 1; i < terms_.size() && d != no_more_docs;) {
				const ordinal_t e = terms_[i]->postings().advance(d);
				if (e == d) {
					++i;
				} else {
					d = lead.advance(e);
					i = 1;
				}
			}
		}
		doc_ = d;
	}
	// Bulk top-k for a conjunction of terms, on the postings without virtual calls: the
	// lead's blocks are windows, skipped whole when the summed bounds cannot compete;
	// inside one, a document whose lead score plus the other terms' window bounds cannot
	// compete is skipped before they move. Scores sum in score()'s order. Counting leaves
	// this to the generic loop.
	task::task<bool> collect_top_k(top_collector& c, slice sl) override {
		if (c.counting || terms_.empty()) { co_return false; }
		auto& lead = terms_[0]->postings();
		window_gate gate;
		for (ordinal_t d = lead.next(); d != no_more_docs;) {
			if (gate.due(d)) { co_await sl.checkpoint(); }
			d = collect_block(c, lead, d);
		}
		co_return true;
	}

	// The lead's block holding d: skipped whole when the bounds cannot compete, else scored
	// document by document. Returns the lead's next document. A plain function, so its locals
	// stay in registers, which a coroutine frame's would not.
	ordinal_t collect_block(top_collector& c, postings_iterator& lead, ordinal_t d) {
		const std::size_t n = terms_.size();
		const ordinal_t end = lead.block_end(d);
		const ordinal_t upto = end == no_more_docs ? no_more_docs - 1 : end;
		// The window's bounds, computed once a threshold exists: at the window's start,
		// or where one first appears inside it (bounding the rest of the window).
		double rest = 0;
		bool bounded = false;
		auto bound = [&](ordinal_t from) {
			bounded = true;
			rest = 0;
			for (std::size_t i = 1; i < n; ++i) { rest += terms_[i]->max_score(from, upto); }
			return terms_[0]->max_score(from, upto) + rest;
		};
		if (const double min = c.min_competitive(); min > 0 && sum_upper(bound(d), n) <= min) {
			return end == no_more_docs ? no_more_docs : lead.advance(end + 1);
		}
		while (d <= upto) {
			const double s = parts_[rank_[0]] = terms_[0]->score_now(d, lead.wdf());
			if (const double min = c.min_competitive(); min > 0) {
				if (!bounded) { bound(d); }
				if (sum_upper(s + rest, n) <= min) {
					d = lead.next();
					continue;
				}
			}
			bool agreed = true;
			for (std::size_t i = 1; i < n; ++i) {
				auto& it = terms_[i]->postings();
				const ordinal_t e = it.advance(d);
				if (e != d) {
					d = lead.advance(e);
					agreed = false;
					break;
				}
				parts_[rank_[i]] = terms_[i]->score_now(d, it.wdf());
			}
			if (agreed) {
				c.collect(d, sum_parts());
				d = lead.next();
			}
		}
		return d;
	}

	ordinal_t doc() const noexcept override { return doc_; }
	ordinal_t next() override { return doc_ = confirm(align(children_[0]->approx_next())); }
	ordinal_t advance(ordinal_t t) override { return doc_ = confirm(align(children_[0]->approx_advance(t))); }
	bool two_phase() const noexcept override { return two_phase_; }
	ordinal_t approx_next() override { return doc_ = align(children_[0]->approx_next()); }
	ordinal_t approx_advance(ordinal_t t) override { return doc_ = align(children_[0]->approx_advance(t)); }
	bool matches() override {
		for (auto& c : children_) {
			if (c->two_phase() && !c->matches()) { return false; }
		}
		return true;
	}
	std::uint64_t cost() const noexcept override { return children_[0]->cost(); }
	void set_min_competitive_score(double s) override { min_ = s; }
	double score() override {
		parts_[rank_[0]] = lead_scored_ == doc_ ? lead_score_ : children_[0]->score();
		for (std::size_t i = 1; i < children_.size(); ++i) { parts_[rank_[i]] = children_[i]->score(); }
		return sum_parts();
	}
	double max_score(ordinal_t from, ordinal_t upto) override {
		double s = 0;
		for (auto& c : children_) { s += c->max_score(from, upto); }
		return s;
	}
	ordinal_t block_end(ordinal_t t) override { return children_[0]->block_end(t); }
	double max_score_total() const noexcept override { return bound_; }
	std::size_t score_terms() const noexcept override { return terms_total(children_); }
	std::unique_ptr<scorer> fresh() const override {
		std::vector<scorer_ptr> kids;
		for (const auto& c : children_) {
			if (auto f = c->fresh()) { kids.push_back(std::move(f)); } else { return nullptr; }
		}
		return std::make_unique<conjunction_scorer>(std::move(kids));
	}

private:
	// Confirms approximate matches until one holds.
	ordinal_t confirm(ordinal_t d) {
		while (d != no_more_docs && two_phase_ && !matches()) { d = align(children_[0]->approx_next()); }
		return d;
	}

	// Leapfrog from the cheapest child until every child agrees. With a minimum competitive
	// score, the lead's blocks are windows: a window whose summed bounds cannot compete is
	// skipped whole, and inside a window a document whose lead score plus the other
	// children's window bounds cannot compete is skipped before the others move.
	ordinal_t align(ordinal_t target) {
		auto& lead = children_[0];
		while (target != no_more_docs) {
			if (min_ > 0) {
				if (window_end_ == no_more_docs || target > window_end_) {
					const ordinal_t end = lead->block_end(target);
					const ordinal_t upto = end == no_more_docs ? target : end;
					double sum = 0;
					for (std::size_t i = 0; i < children_.size(); ++i) { sum += window_bounds_[i] = children_[i]->max_score(target, upto); }
					if (sum_upper(sum, children_.size()) <= min_) {
						if (end == no_more_docs) { return no_more_docs; }
						target = lead->approx_advance(end + 1);
						continue;
					}
					window_end_ = end;
					rest_bound_ = 0;  // summed, not subtracted from sum, so rounding stays upward
					for (std::size_t i = 1; i < children_.size(); ++i) { rest_bound_ += window_bounds_[i]; }
				}
				if (lead->two_phase() && !lead->matches()) {
					target = lead->approx_next();
					continue;
				}
				lead_score_ = lead->score();
				lead_scored_ = target;
				if (sum_upper(lead_score_ + rest_bound_, children_.size()) <= min_) {
					target = lead->approx_next();
					continue;
				}
			}
			bool agreed = true;
			for (std::size_t i = 1; i < children_.size(); ++i) {
				ordinal_t d = children_[i]->doc() >= target && started_[i] ? children_[i]->doc() : children_[i]->approx_advance(target);
				started_[i] = true;
				if (d != target) {
					target = lead->approx_advance(d);
					agreed = false;
					break;
				}
			}
			if (agreed) { return target; }
		}
		return no_more_docs;
	}

	double sum_parts() const noexcept {
		double s = parts_[0];
		for (std::size_t i = 1; i < parts_.size(); ++i) { s += parts_[i]; }
		return s;
	}

	std::vector<scorer_ptr> children_;
	std::vector<std::uint8_t> started_;  // whether each child has been positioned
	std::vector<double> window_bounds_;
	std::vector<std::size_t> rank_;      // each child's position in the given order
	std::vector<double> parts_;          // the current document's scores, in the given order
	ordinal_t doc_ = 0, window_end_ = no_more_docs, lead_scored_ = no_more_docs;
	double bound_ = 0, min_ = 0, rest_bound_ = 0, lead_score_ = 0;
	bool two_phase_ = false;
	std::vector<term_scorer*> terms_;  // every child when all are terms, else empty
};

// Documents at least `need` children match (1: any, the OR; all of them: the AND's documents);
// score = sum of the matching children's scores (docs/mechanisms/query-operators.md).
class disjunction_scorer final : public scorer {
public:
	// Clauses ordered by bound, lowest first, for the MaxScore partition; their scores sum
	// in the given order, so a document scores the same in every segment. Throws
	// std::invalid_argument unless 1 <= need <= the children's count (or need is 1).
	explicit disjunction_scorer(std::vector<scorer_ptr> children, std::size_t need = 1)
		: rank_(children.size()), parts_(children.size()), lazy_(children.size(), 0), tail_(children.size(), 0), need_(need) {
		if (need == 0 || (need > 1 && need > children.size())) { throw std::invalid_argument("prospect: a disjunction needs 1 to n matching clauses"); }
		std::vector<std::size_t> by_bound(children.size());
		for (std::size_t i = 0; i < by_bound.size(); ++i) { by_bound[i] = i; }
		std::stable_sort(by_bound.begin(), by_bound.end(), [&](std::size_t a, std::size_t b) { return children[a]->max_score_total() < children[b]->max_score_total(); });
		for (std::size_t i = 0; i < by_bound.size(); ++i) {
			children_.push_back(std::move(children[by_bound[i]]));
			rank_[i] = by_bound[i];
		}
		for (const auto& c : children_) {
			cost_ += c->cost();
			bound_ += c->max_score_total();
		}
		essential_from_ = 0;
		if (need_ > 1) {
			// The need - 1 costliest clauses (the tail): any need clauses include one of the
			// others, so candidates come from the others and the tail is probed per candidate.
			std::vector<std::size_t> by_cost(children_.size());
			for (std::size_t i = 0; i < by_cost.size(); ++i) { by_cost[i] = i; }
			std::stable_sort(by_cost.begin(), by_cost.end(), [&](std::size_t a, std::size_t b) { return children_[a]->cost() > children_[b]->cost(); });
			for (std::size_t k = 0; k + 1 < need_; ++k) {
				tail_[by_cost[k]] = lazy_[by_cost[k]] = 1;
				tail_cost_ += children_[by_cost[k]]->cost();
			}
			lazy_count_ = need_ - 1;
			planes_ = std::size_t(std::bit_width(children_.size()));
		}
	}

	// MaxScore: the lowest-bound clauses whose bounds sum to at most `s` cannot produce a
	// competitive document alone, so candidates come only from the rest ("essential"); the
	// others are lazy, positioned on demand. With need > 1 the tail stays lazy instead until
	// the bound prefix costs more.
	void set_min_competitive_score(double s) override {
		double sum = 0;
		std::size_t from = 0;
		while (from < children_.size() && sum_upper(sum + children_[from]->max_score_total(), from + 1) <= s) { sum += children_[from++]->max_score_total(); }
		if (from <= essential_from_) { return; }
		essential_from_ = from;
		if (need_ > 1) {
			std::uint64_t prefix_cost = 0;
			for (std::size_t i = 0; i < from; ++i) { prefix_cost += children_[i]->cost(); }
			if (prefix_cost <= tail_cost_) { return; }
		}
		for (std::size_t i = 0; i < children_.size(); ++i) { lazy_[i] = i < from; }
		lazy_count_ = from;
		if (started_) { rebuild_heap(); }
	}

	double current_bound() override {
		double b = 0;
		for (auto& c : children_) {
			if (c->doc() == doc_) { b += c->max_score_total(); }
		}
		// Lazy clauses may match without being positioned yet.
		for (std::size_t i = 0; i < children_.size(); ++i) { b += !lazy_[i] || children_[i]->doc() == doc_ ? 0 : children_[i]->max_score_total(); }
		return b;
	}
	ordinal_t doc() const noexcept override { return doc_; }
	ordinal_t next() override {
		if (linear()) { return advance_linear(started_ ? doc_ + 1 : 0); }
		if (!started_) {
			started_ = true;
			for (std::size_t i = 0; i < children_.size(); ++i) { heap_push(i, children_[i]->next()); }
		} else {
			advance_matching(doc_ + 1);
		}
		return doc_ = settle();
	}
	ordinal_t advance(ordinal_t t) override {
		if (linear()) { return advance_linear(t); }
		if (!started_) {
			started_ = true;
			for (std::size_t i = 0; i < children_.size(); ++i) { heap_push(i, children_[i]->advance(t)); }
		} else {
			advance_matching(t);
		}
		return doc_ = settle();
	}
	std::uint64_t cost() const noexcept override { return cost_; }
	double score() override {
		for (std::size_t i = 0; i < children_.size(); ++i) {
			auto& c = children_[i];
			if (lazy_[i] && c->doc() < doc_) { c->advance(doc_); }  // positioned on demand
			parts_[rank_[i]] = c->doc() == doc_ ? c->score() : 0.0;
		}
		return sum_parts();
	}
	double max_score(ordinal_t from, ordinal_t upto) override {
		double s = 0;
		for (auto& c : children_) { s += c->max_score(from, upto); }
		return s;
	}
	ordinal_t block_end(ordinal_t t) override {
		ordinal_t e = no_more_docs;
		for (std::size_t i = 0; i < children_.size(); ++i) {
			if (!lazy_[i]) { e = std::min(e, children_[i]->block_end(t)); }
		}
		return e;
	}
	double max_score_total() const noexcept override { return bound_; }
	std::size_t score_terms() const noexcept override { return terms_total(children_); }

	// A clause matching every document makes the union all of them; two clauses with known
	// counts give |A| + |B| - |A and B|, counted on fresh copies.
	task::task<std::optional<std::uint64_t>> exact_count(slice sl) override;

	// Block-max MaxScore over windows of 4,096 ordinals (see the definition).
	task::task<bool> collect_top_k(top_collector& c, slice sl) override;
	// One window's buffers: scores per clause, bounds, the clause order, the match bits.
	struct window_buffers {
		static constexpr ordinal_t window = 4096;
		// counted: need > 1, which keeps each clause's own match bits too.
		window_buffers(std::size_t clauses, bool counted) : acc(clauses * window, 0.0), bound(clauses), below(clauses + 1), order(clauses), own(counted ? clauses * (window / 64) : 0) {}
		std::vector<double> acc, bound, below;
		std::vector<std::size_t> order;
		std::vector<std::uint64_t> own;
		std::uint64_t bits[window / 64];
	};
	// Counted: need > 1, so each document counts its clauses.
	template <bool Counted>
	bool collect_window(top_collector& c, bool count_here, ordinal_t& window_min, window_buffers& buf);
	bool counts_apart() const noexcept override { return true; }
	// A match scores the sum of its clauses' non-negative scores, at least any one's (F13). With
	// need > 1 a clause's documents need not match, so its seed says nothing.
	double seed(std::size_t k) override {
		if (need_ > 1) { return 0.0; }
		double s = 0.0;
		for (const auto& c : children_) { s = std::max(s, c->seed(k)); }
		return s;
	}

	std::unique_ptr<scorer> fresh() const override {
		std::vector<scorer_ptr> kids(children_.size());
		for (std::size_t i = 0; i < children_.size(); ++i) {
			if (auto f = children_[i]->fresh()) { kids[rank_[i]] = std::move(f); } else { return nullptr; }
		}
		return std::make_unique<disjunction_scorer>(std::move(kids), need_);
	}

	// Each child fills its own matches (positioning lazy ones first); with need > 1 they add
	// into bit-plane counters instead, and the documents counting need or more are set. Lazy
	// clauses may lag behind doc(): their matches below it are not this fill's, so then the
	// children fill a buffer of their own, masked from doc() on.
	void fill(ordinal_t base, ordinal_t end, std::uint64_t* bits) override {
		if (need_ > 1) {
			fill_counted(base, end, bits);
			return;
		}
		const bool lagging = lazy_count_ && started_ && doc_ > base;
		std::uint64_t own[window_ordinals / 64];
		std::uint64_t* const into = lagging ? own : bits;
		const std::size_t words = std::size_t(end - base + 63) / 64;
		if (lagging) { std::fill(own, own + words, 0); }
		for (std::size_t i = 0; i < children_.size(); ++i) {
			auto& c = children_[i];
			if (c->doc() < base || (!started_)) { c->advance(base); }
			if (c->doc() < end) { c->fill(base, end, into); }
		}
		if (lagging) {
			for (std::size_t w = 0; w < words; ++w) { bits[w] |= own[w] & from_mask(base + ordinal_t(w * 64), doc_); }
		}
		started_ = true;
		rebuild_heap();
		doc_ = heap_.empty() ? no_more_docs : heap_.front().first;
	}

private:
	// A few clauses with no lazy ones advance directly to the minimum, without a heap.
	bool linear() const noexcept { return children_.size() <= 4 && lazy_count_ == 0 && heap_.empty(); }
	ordinal_t advance_linear(ordinal_t t) {
		ordinal_t d = no_more_docs;
		for (auto& c : children_) {
			if (!started_ || c->doc() < t) { c->advance(t); }
			d = std::min(d, c->doc());
		}
		started_ = true;
		return doc_ = d;
	}

	using entry = std::pair<ordinal_t, std::size_t>;
	static bool later(const entry& a, const entry& b) noexcept { return a.first > b.first; }
	void heap_push(std::size_t i, ordinal_t d) {
		if (d == no_more_docs || lazy_[i]) { return; }
		heap_.push_back({d, i});
		std::push_heap(heap_.begin(), heap_.end(), later);
	}
	void advance_matching(ordinal_t t) {
		while (!heap_.empty() && heap_.front().first < t) {
			std::pop_heap(heap_.begin(), heap_.end(), later);
			std::size_t i = heap_.back().second;
			heap_.pop_back();
			heap_push(i, children_[i]->advance(t));
		}
	}
	// The heap after the lazy set changed or the children moved: every other clause where it
	// stands, one behind the current document (lazy until now) moved up to it first.
	void rebuild_heap() {
		heap_.clear();
		for (std::size_t i = 0; i < children_.size(); ++i) {
			if (lazy_[i]) { continue; }
			if (children_[i]->doc() < doc_) { children_[i]->advance(doc_); }
			heap_push(i, children_[i]->doc());
		}
	}
	// The first candidate holding need clauses: the heap's first, with need 1.
	ordinal_t settle() {
		while (!heap_.empty()) {
			const ordinal_t d = heap_.front().first;
			if (need_ == 1 || holds_enough(d)) { return d; }
			advance_matching(d + 1);
		}
		return no_more_docs;
	}
	// Whether d, the heap's first, holds need clauses: the candidates on it, then lazy clauses
	// probed while they can still make up the count.
	bool holds_enough(ordinal_t d) {
		std::size_t held = 0;
		for (const auto& e : heap_) { held += e.first == d; }
		std::size_t left = lazy_count_;
		for (std::size_t i = 0; i < children_.size() && held < need_; ++i) {
			if (!lazy_[i]) { continue; }
			if (held + left < need_) { return false; }
			--left;
			auto& c = children_[i];
			if (c->doc() < d) { c->advance(d); }
			held += c->doc() == d;
		}
		return held >= need_;
	}
	// The bits of the 64 ordinals from lo that are at or past from.
	static std::uint64_t from_mask(ordinal_t lo, ordinal_t from) noexcept {
		return from <= lo ? ~std::uint64_t(0) : from - lo >= 64 ? 0 : ~std::uint64_t(0) << (from - lo);
	}
	// fill with need > 1: plane p holds bit p of each document's clause count.
	void fill_counted(ordinal_t base, ordinal_t end, std::uint64_t* bits) {
		constexpr std::size_t W = window_ordinals / 64;
		const std::size_t words = std::size_t(end - base + 63) / 64;
		const ordinal_t from = started_ && doc_ > base ? doc_ : base;  // matches before doc() are not this fill's
		counts_.assign(planes_ * W, 0);
		std::uint64_t one[W];
		for (auto& c : children_) {
			if (c->doc() < base || !started_) { c->advance(base); }
			if (c->doc() >= end) { continue; }
			std::fill(one, one + words, 0);
			c->fill(base, end, one);
			for (std::size_t w = 0; w < words; ++w) {
				for (std::uint64_t carry = one[w], p = 0; carry; ++p) {
					std::uint64_t& v = counts_[p * W + w];
					const std::uint64_t next = v & carry;
					v ^= carry;
					carry = next;
				}
			}
		}
		for (std::size_t w = 0; w < words; ++w) {
			// count >= need, compared from the top plane down.
			std::uint64_t greater = 0, equal = ~std::uint64_t(0);
			for (std::size_t p = planes_; p-- > 0;) {
				const std::uint64_t v = counts_[p * W + w];
				if ((need_ >> p) & 1) {
					equal &= v;
				} else {
					greater |= equal & v;
					equal &= ~v;
				}
			}
			bits[w] |= (greater | equal) & from_mask(base + ordinal_t(w * 64), from);
		}
		started_ = true;
		rebuild_heap();
		doc_ = settle();
	}

	double sum_parts() const noexcept {
		double s = 0;
		for (double p : parts_) { s += p; }
		return s;
	}

	std::vector<scorer_ptr> children_;
	std::vector<std::size_t> rank_;  // each child's position in the given order
	std::vector<double> parts_;      // the current document's scores, in the given order
	std::vector<entry> heap_;
	std::vector<std::uint8_t> lazy_;  // clauses outside the heap, positioned on demand
	std::vector<std::uint8_t> tail_;  // need > 1: the need - 1 costliest clauses
	std::vector<std::uint64_t> counts_;  // fill_counted's bit planes
	ordinal_t doc_ = 0;
	std::uint64_t cost_ = 0, tail_cost_ = 0;
	double bound_ = 0;
	std::size_t essential_from_ = 0;  // the MaxScore prefix by bound
	std::size_t lazy_count_ = 0;
	std::size_t need_ = 1, planes_ = 0;
	bool started_ = false;
};

// Documents the required child matches; adds the optional child's score where it matches
// too (Xapian AND_MAYBE, Lucene MUST + SHOULD).
class required_optional_scorer final : public scorer {
public:
	required_optional_scorer(scorer_ptr required, scorer_ptr optional) : req_(std::move(required)), opt_(std::move(optional)) {}
	ordinal_t doc() const noexcept override { return doc_; }
	ordinal_t next() override { return doc_ == no_more_docs ? doc_ : doc_ = prune(req_->next()); }
	ordinal_t advance(ordinal_t t) override { return doc_ == no_more_docs ? doc_ : doc_ = prune(req_->advance(t)); }
	std::uint64_t cost() const noexcept override { return req_->cost(); }
	double score() override {
		const ordinal_t d = req_->doc();
		double s = req_scored_ == d ? req_score_ : req_->score();
		if (optional_at(d) == d) { s += opt_->score(); }
		return s;
	}
	double max_score(ordinal_t from, ordinal_t upto) override { return req_->max_score(from, upto) + opt_->max_score(from, upto); }
	ordinal_t block_end(ordinal_t t) override { return req_->block_end(t); }
	double max_score_total() const noexcept override { return req_->max_score_total() + opt_->max_score_total(); }
	std::size_t score_terms() const noexcept override { return req_->score_terms() + opt_->score_terms(); }
	void set_min_competitive_score(double s) override {
		min_ = s;
		// Each side's minimum is s less the other's bound, lowered by a margin (see below).
		if (const double m = side_minimum(s, opt_->max_score_total(), opt_->score_terms()); m > 0) { req_->set_min_competitive_score(m); }
		// A required side that cannot compete alone makes the optional side required: it gets
		// the difference as its own minimum, and a union there prunes its cheap clauses.
		if (const double m = side_minimum(s, req_->max_score_total(), req_->score_terms()); m > 0) { opt_->set_min_competitive_score(m); }
	}
	task::task<std::optional<std::uint64_t>> exact_count(slice sl) override { return req_->exact_count(sl); }  // the optional side never filters
	std::unique_ptr<scorer> fresh() const override {
		auto r = req_->fresh(), o = opt_->fresh();
		if (!r || !o) { return nullptr; }
		return std::make_unique<required_optional_scorer>(std::move(r), std::move(o));
	}

private:
	// The minimum for one side's score x given the other's bound R (the floating-point sum of
	// its n leaf bounds): 0 for none. A document competes when fl(x + y) > s, which needs
	// x + y > s exactly (rounding is monotone and s is a double), so x > s - y. The other side's
	// score y sums the same leaves as R in another order, so y <= R (1 + 2 (n-1) 2^-53 +
	// O((n 2^-53)^2)) <= R + n 2^-52 s, since R <= s here. The margin of (n + 2) 2^-52 s covers
	// that, the half ulp of s - R and the half ulp of the second subtraction (each at most
	// 2^-53 s), with one 2^-52 s to spare; nextafter makes the result strictly lower. So
	// x <= result implies x + y < s and the document cannot compete. The second-order
	// term stays covered to about 2^26 leaves; past 2^20 there is no minimum (only pruning lost).
	static double side_minimum(double s, double R, std::size_t n) noexcept {
		if (n > (std::size_t(1) << 20)) { return 0.0; }
		const double t = s - R;
		if (!(t > 0)) { return 0.0; }
		return std::nextafter(t - double(n + 2) * 0x1p-52 * s, -std::numeric_limits<double>::infinity());
	}

	// The optional side's first match at or after d, positioning it there.
	ordinal_t optional_at(ordinal_t d) {
		if (opt_started_ && opt_->doc() >= d) { return opt_->doc(); }
		opt_started_ = true;
		return opt_->advance(d);
	}

	// With a minimum competitive score, the first required match at or after d that can
	// compete. Ported from Lucene's ReqOptSumScorer (Apache-2.0; see NOTICE): windows whose
	// two bounds cannot compete are skipped, and where the required bound alone cannot, the
	// optional side is required too and the two leapfrog. Inside a window, a required match
	// whose score plus the optional bound cannot compete is skipped before the optional moves.
	ordinal_t prune(ordinal_t d) {
		while (min_ > 0 && d != no_more_docs) {
			if (window_end_ == no_more_docs || d > window_end_) { open_window(d); }
			if (sum_upper(req_bound_ + opt_bound_, 2) <= min_) {
				d = past_window();
				continue;
			}
			if (sum_upper(req_bound_, 2) <= min_) {
				if (const ordinal_t o = optional_at(d); o != d) {
					// Past the window, the next window decides, unless the required side can
					// never compete alone (Lucene's upperBound).
					const bool alone = sum_upper(req_->max_score_total(), 2) > min_;
					d = o > window_end_ && alone ? past_window() : o == no_more_docs ? no_more_docs : req_->advance(o);
					continue;
				}
			}
			req_score_ = req_->score();
			req_scored_ = d;
			if (sum_upper(req_score_ + opt_bound_, 2) > min_) { return d; }
			d = req_->next();
		}
		return d;
	}

	// The window from d to the end of the required side's block, and both sides' bounds over
	// it; the optional side adds nothing when its next match lies past it (Lucene's
	// getMaxScore). Lucene also ends a window at the optional side's block, which measured
	// slower here: more windows, each bounded again.
	void open_window(ordinal_t d) {
		window_end_ = std::min(req_->block_end(d), no_more_docs - 1);
		req_bound_ = req_->max_score(d, window_end_);
		opt_bound_ = opt_started_ && opt_->doc() > window_end_ ? 0.0 : opt_->max_score(d, window_end_);
	}
	ordinal_t past_window() { return window_end_ >= no_more_docs - 1 ? no_more_docs : req_->advance(window_end_ + 1); }

	scorer_ptr req_, opt_;
	bool opt_started_ = false;
	double min_ = 0, req_score_ = 0, req_bound_ = 0, opt_bound_ = 0;
	ordinal_t doc_ = 0, req_scored_ = no_more_docs, window_end_ = no_more_docs;
};

// Documents `include` matches and `exclude` does not; scores come from `include`.
class exclusion_scorer final : public scorer {
public:
	exclusion_scorer(scorer_ptr include, scorer_ptr exclude) : in_(std::move(include)), ex_(std::move(exclude)) {}
	ordinal_t doc() const noexcept override { return in_->doc(); }
	ordinal_t next() override { return skip(in_->next()); }
	ordinal_t advance(ordinal_t t) override { return skip(in_->advance(t)); }
	std::uint64_t cost() const noexcept override { return in_->cost(); }
	double score() override { return in_->score(); }
	double max_score(ordinal_t from, ordinal_t upto) override { return in_->max_score(from, upto); }
	ordinal_t block_end(ordinal_t t) override { return in_->block_end(t); }
	double max_score_total() const noexcept override { return in_->max_score_total(); }
	std::size_t score_terms() const noexcept override { return in_->score_terms(); }
	void set_min_competitive_score(double s) override { in_->set_min_competitive_score(s); }
	double current_bound() override { return in_->current_bound(); }
	// |include| - |include and exclude| for a term minus a term.
	task::task<std::optional<std::uint64_t>> exact_count(slice sl) override;
	// A term minus any clauses: the term's bulk top-k, each hit that could enter probed against
	// the excluded clauses (p7-exclusion.md); a scorer, until the result, is the generic loop's.
	task::task<bool> collect_top_k(top_collector& c, slice sl) override {
		if (c.counting) { co_return false; }
		scorer* in = in_.get();
		while (auto* e = dynamic_cast<exclusion_scorer*>(in)) { in = e->in_.get(); }
		auto* t = dynamic_cast<term_scorer*>(in);
		if (!t) { co_return false; }
		exclusion_probe probe;
		const bool restarts = t->steps_back(c);
		for (exclusion_scorer* e = this; e; e = dynamic_cast<exclusion_scorer*>(e->in_.get())) {
			if (!probe.add(*e->ex_, restarts)) { co_return false; }
		}
		struct unset {
			term_scorer* t;
			~unset() { t->probe(nullptr); }
		} guard{t};
		t->probe(&probe);
		co_return co_await t->collect_top_k(c, sl);
	}

	// Counting windows: include's window bits AND NOT exclude's, when filling the exclude
	// side costs less than stepping it once per included document (about a block each).
	void fill(ordinal_t base, ordinal_t end, std::uint64_t* bits) override {
		if (ex_->cost() > in_->cost() * format::block) {
			scorer::fill(base, end, bits);
			return;
		}
		std::uint64_t inc[64] = {}, exc[64] = {};
		const std::size_t words = std::size_t(end - base + 63) / 64;
		in_->fill(base, end, inc);
		if (!ex_started_ || ex_->doc() < base) {
			ex_started_ = true;
			ex_->advance(base);
		}
		if (ex_->doc() < end) { ex_->fill(base, end, exc); }
		for (std::size_t w = 0; w < words; ++w) { bits[w] |= inc[w] & ~exc[w]; }
		skip(in_->doc());
	}
	std::unique_ptr<scorer> fresh() const override {
		auto i = in_->fresh(), e = ex_->fresh();
		if (!i || !e) { return nullptr; }
		return std::make_unique<exclusion_scorer>(std::move(i), std::move(e));
	}

private:
	ordinal_t skip(ordinal_t d) {
		while (d != no_more_docs) {
			if (!ex_started_ || ex_->doc() < d) {
				ex_started_ = true;
				ex_->advance(d);
			}
			if (ex_->doc() != d) { return d; }
			d = in_->next();
		}
		return d;
	}
	scorer_ptr in_, ex_;
	bool ex_started_ = false;
};

// Documents where the terms occur at their relative positions (consecutive by default); Lucene-style scoring with the
// phrase frequency as tf and the summed idf of its terms.
class phrase_scorer final : public scorer, public recycled<phrase_scorer> {
public:
	// Lucene scores the phrase frequency with the terms' summed idf; Xapian (term_weights
	// given, one per phrase term) sums each term's own weight for the document. A term
	// repeated in the phrase is iterated and decoded once.
	// window > 0 makes it NEAR: the terms (repeats counted) at distinct positions, in any
	// order, spanning fewer than window positions; NEAR needs term_weights.
	// Lucene mode reads `stats` and each term's `df` (index-wide, one per phrase term) when
	// given, else the segment's. `offsets` (one per term) are the terms' relative positions
	// in the phrase, with gaps for removed words; empty means 0..n-1 (consecutive).
	phrase_scorer(const inverted_plugin::reader& seg, const std::vector<format::term_info>& infos, std::vector<weight> term_weights = {}, std::uint32_t window = 0,
		const statistics* stats = nullptr, std::span<const std::uint64_t> df = {}, std::span<const std::uint32_t> offsets = {})
		: seg_(&seg), term_weights_(std::move(term_weights)), window_(window) {
		if (!offsets.empty() && offsets.size() != infos.size()) { throw std::invalid_argument("strata: one offset per phrase term"); }
		if (window_ && term_weights_.size() != infos.size()) { throw std::invalid_argument("strata: NEAR needs a weight per term"); }
		if (!df.empty() && df.size() != infos.size()) { throw std::invalid_argument("strata: one document frequency per phrase term"); }
		const statistics st = stats ? *stats : statistics(seg);
		double idf = 0;
		infos_.reserve(infos.size());
		terms_.reserve(infos.size());
		readers_.reserve(infos.size());
		slots_.reserve(infos.size());
		for (std::size_t k = 0; k < infos.size(); ++k) {
			const auto& info = infos[k];
			idf += weight::bm25(st, df.empty() ? info.df : df[k]).idf;
			std::size_t u = 0;
			while (u < infos_.size() && !(infos_[u].postings == info.postings && infos_[u].positions == info.positions && infos_[u].df == info.df)) { ++u; }
			if (u == infos_.size()) {
				infos_.push_back(info);
				terms_.push_back(std::make_unique<postings_iterator>(seg, info));
				readers_.push_back(std::make_unique<positions_reader>(seg, info));
				if (info.df < cost_) {
					cost_ = info.df;
					lead_ = u;
				}
			}
			slots_.push_back({u, std::uint32_t(k), offsets.empty() ? std::uint32_t(k) : offsets[k]});
		}
		for (std::size_t u = 0; u < terms_.size(); ++u) {
			if (u != lead_) { others_.push_back(u); }
		}
		std::sort(others_.begin(), others_.end(), [&](std::size_t a, std::size_t b) { return infos_[a].df < infos_[b].df; });
		started_.assign(terms_.size(), false);
		positions_.resize(terms_.size());
		decoded_.assign(terms_.size(), no_more_docs);
		counts_.resize(terms_.size());
		weight_ = weight::bm25(st, 1);
		weight_.idf = idf;
		bound_ = idf;  // tf / (tf + norm) < 1
		if (!term_weights_.empty()) {
			bound_ = 0;
			for (const auto& sl : slots_) {
				double best = 0;
				for (const auto& p : infos_[sl.term].impacts) { best = std::max(best, term_weights_[sl.offset](p.wdf, format::decode_length(p.length))); }
				bound_ += best;
			}
		}
	}
	ordinal_t doc() const noexcept override { return doc_; }
	ordinal_t next() override { return doc_ = find(terms_[lead_]->next()); }
	ordinal_t advance(ordinal_t t) override { return doc_ = find(terms_[lead_]->advance(t)); }
	bool two_phase() const noexcept override { return true; }
	ordinal_t approx_next() override { return doc_ = align(terms_[lead_]->next()); }
	ordinal_t approx_advance(ordinal_t t) override { return doc_ = align(terms_[lead_]->advance(t)); }
	bool matches() override {
		if (checked_ != doc_) {
			checked_ = doc_;
			matched_ = phrase_freq(false) > 0;
		}
		return matched_;
	}
	std::uint64_t cost() const noexcept override { return cost_; }
	double score() override {
		if (term_weights_.empty()) {
			if (freq_doc_ != doc_) {
				freq_doc_ = doc_;
				freq_ = phrase_freq(true);
			}
			return weight_.by_norm(freq_, seg_->norm(doc_));
		}
		double s = 0;
		const std::uint32_t len = seg_->length(doc_);
		for (const auto& sl : slots_) { s += term_weights_[sl.offset](terms_[sl.term]->wdf(), len); }
		return s;
	}
	// Lucene mode: the phrase frequency is at most each term's position count, which is its
	// wdf when counts are wdf, so those terms' pairs bound the phrase weight and the
	// smallest such bound holds; other terms do not bound it. Xapian mode sums the terms'
	// own bounds.
	double max_score(ordinal_t from, ordinal_t upto) override {
		if (!term_weights_.empty()) {
			double sum = 0;
			for (const auto& sl : slots_) { sum += range_bound(*terms_[sl.term], term_weights_[sl.offset], from, upto); }
			return std::min(sum, bound_);
		}
		double best = bound_;
		for (auto& t : terms_) {
			if (t->info().flags & format::counts_are_wdf) { best = std::min(best, range_bound(*t, weight_, from, upto)); }
		}
		return best;
	}
	void set_min_competitive_score(double s) override { min_ = s; }
	ordinal_t block_end(ordinal_t t) override { return terms_[lead_]->block_end(t); }
	double max_score_total() const noexcept override { return bound_; }
	std::size_t score_terms() const noexcept override { return std::max<std::size_t>(1, slots_.size()); }

private:
	struct slot {
		std::size_t term;      // index into terms_
		std::uint32_t offset;  // index of the term in the phrase (its weight)
		std::uint32_t pos;     // relative position in the phrase
	};

	// The next document at or after d holding every term, leapfrogging from the rarest.
	ordinal_t align(ordinal_t d) {
		while (d != no_more_docs) {
			bool all = true;
			for (const std::size_t i : others_) {
				ordinal_t e = started_[i] && terms_[i]->doc() >= d ? terms_[i]->doc() : terms_[i]->advance(d);
				started_[i] = true;
				if (e != d) {
					d = terms_[lead_]->advance(e);
					all = false;
					break;
				}
			}
			if (all) { return d; }
		}
		return no_more_docs;
	}

	// The next document at or after d where the phrase occurs. With a minimum competitive
	// score, the lead's blocks whose phrase bound cannot compete are skipped unverified.
	ordinal_t find(ordinal_t d) {
		d = align(d);
		while (d != no_more_docs) {
			if (min_ > 0 && (window_end_ == no_more_docs || d > window_end_)) {
				// The lead's block bound alone (one skip entry) is a valid, cheap bound.
				const ordinal_t end = terms_[lead_]->block_end(d);
				if (lead_bound(d, end == no_more_docs ? d : end) <= min_) {
					if (end == no_more_docs) { return no_more_docs; }
					d = align(terms_[lead_]->advance(end + 1));
					continue;
				}
				window_end_ = end;
			}
			checked_ = d;
			if (min_ > 0 && !can_compete(d)) {
				matched_ = false;
				d = align(terms_[lead_]->next());
				continue;
			}
			if ((matched_ = phrase_freq(false) > 0)) { return d; }
			d = align(terms_[lead_]->next());
		}
		return no_more_docs;
	}

	// Whether the document the terms are aligned on can score above the minimum competitive
	// score, from counts alone: the phrase frequency is at most the smallest term count, and
	// the weight grows with it (Xapian mode sums the terms' weights, which positions do not change).
	bool can_compete(ordinal_t d) {
		if (!term_weights_.empty()) { return sum_upper(score_terms_weights(d), slots_.size()) > min_; }
		std::uint32_t most = ~std::uint32_t(0);
		for (std::size_t u = 0; u < terms_.size(); ++u) {
			counts_[u] = readers_[u]->count(*terms_[u]);
			most = std::min(most, counts_[u]);
		}
		return sum_upper(weight_.by_norm(most, seg_->norm(d)), 1) > min_;
	}
	double score_terms_weights(ordinal_t d) {
		double s = 0;
		const std::uint32_t len = seg_->length(d);
		for (const auto& sl : slots_) { s += term_weights_[sl.offset](terms_[sl.term]->wdf(), len); }
		return s;
	}

	double lead_bound(ordinal_t from, ordinal_t upto) {
		if (!term_weights_.empty()) { return max_score(from, upto); }
		if (!(terms_[lead_]->info().flags & format::counts_are_wdf)) { return bound_; }
		return std::min(bound_, range_bound(*terms_[lead_], weight_, from, upto));
	}

	// The current document's positions of unique term u, decoded once per document.
	std::span<const std::uint32_t> positions(std::size_t u) {
		if (decoded_[u] != terms_[u]->doc()) {
			positions_[u] = readers_[u]->read(*terms_[u]);
			decoded_[u] = terms_[u]->doc();
		}
		return positions_[u];
	}

	// Occurrences of the phrase in the current document, or with all false 1 at the first
	// one: starts from the (term, offset) slot whose term has the fewest positions and
	// intersects the others into it, stopping once nothing is left.
	std::uint32_t phrase_freq(bool all) {
		if (window_) { return near_freq(); }
		for (std::size_t u = 0; u < terms_.size(); ++u) { counts_[u] = readers_[u]->count(*terms_[u]); }
		if (!all && slots_.size() == 2) { return pair_match(); }
		order_.assign(slots_.begin(), slots_.end());
		for (std::size_t i = 1; i < order_.size(); ++i) {  // insertion sort: a handful of slots
			for (std::size_t j = i; j > 0 && counts_[order_[j].term] < counts_[order_[j - 1].term]; --j) { std::swap(order_[j], order_[j - 1]); }
		}
		const slot first = order_[0];
		const auto lead = positions(first.term);
		if (!all) {
			// Each other slot's cursor only moves forward as the candidates rise; its positions
			// are decoded when first needed.
			lists_.assign(order_.size() - 1, {{}, unread});
			for (std::uint32_t p : lead) {
				if (p < first.pos) { continue; }
				std::size_t k = 1;
				for (; k < order_.size(); ++k) {
					auto& [pos, j] = lists_[k - 1];
					if (j == unread) {
						pos = positions(order_[k].term);
						j = 0;
					}
					const std::uint32_t want = p - first.pos + order_[k].pos;
					while (j < pos.size() && pos[j] < want) { ++j; }
					if (j == pos.size()) { return 0; }
					if (pos[j] != want) { break; }
				}
				if (k == order_.size()) { return 1; }
			}
			return 0;
		}
		candidates_.clear();
		for (std::uint32_t p : lead) {
			if (p >= first.pos) { candidates_.push_back(p - first.pos); }
		}
		for (std::size_t k = 1; k < order_.size() && !candidates_.empty(); ++k) {
			const auto pos = positions(order_[k].term);
			const std::uint32_t offset = order_[k].pos;
			std::size_t keep = 0, j = 0;
			for (std::uint32_t c : candidates_) {
				const std::uint32_t want = c + offset;
				while (j < pos.size() && pos[j] < want) { ++j; }
				if (j < pos.size() && pos[j] == want) { candidates_[keep++] = c; }
			}
			candidates_.resize(keep);
		}
		return std::uint32_t(candidates_.size());
	}

	// phrase_freq(false) for two slots: the slot whose term has fewer positions leads (the first on
	// a tie), and the other term's positions are read when the lead has a candidate.
	std::uint32_t pair_match() {
		const slot& a = counts_[slots_[1].term] < counts_[slots_[0].term] ? slots_[1] : slots_[0];
		const slot& b = &a == &slots_[0] ? slots_[1] : slots_[0];
		std::span<const std::uint32_t> pos;
		std::size_t j = 0;
		bool read = false;
		for (const std::uint32_t p : positions(a.term)) {
			if (p < a.pos) { continue; }
			if (!read) {
				pos = positions(b.term);
				read = true;
			}
			const std::uint32_t want = p - a.pos + b.pos;
			while (j < pos.size() && pos[j] < want) { ++j; }
			if (j == pos.size()) { return 0; }
			if (pos[j] == want) { return 1; }
		}
		return 0;
	}

	// NEAR: 1 when some window of fewer than window_ positions holds every term as often as
	// it repeats in the query (distinct positions), else 0. Slides over the terms' positions
	// merged in order.
	std::uint32_t near_freq() {
		need_.assign(terms_.size(), 0);
		for (const auto& sl : slots_) { ++need_[sl.term]; }
		merged_.clear();
		for (std::size_t u = 0; u < terms_.size(); ++u) {
			const auto pos = positions(u);
			if (pos.size() < need_[u]) { return 0; }
			for (std::uint32_t p : pos) { merged_.push_back({p, u}); }
		}
		std::sort(merged_.begin(), merged_.end());
		have_.assign(terms_.size(), 0);
		std::size_t satisfied = 0, lo = 0;
		for (std::size_t hi = 0; hi < merged_.size(); ++hi) {
			if (++have_[merged_[hi].second] == need_[merged_[hi].second]) { ++satisfied; }
			while (merged_[hi].first - merged_[lo].first >= window_) {
				if (have_[merged_[lo].second]-- == need_[merged_[lo].second]) { --satisfied; }
				++lo;
			}
			if (satisfied == terms_.size()) { return 1; }
		}
		return 0;
	}

	// A bound on w over [from, upto] from one term's skip data: the smallest skip entry
	// covering the range (its block, its group, or the whole term).
	static double range_bound(postings_iterator& it, const weight& w, ordinal_t from, ordinal_t upto) {
		auto pairs_bound = [&](std::span<const format::impact> pairs) {
			double best = 0;
			for (const auto& p : pairs) { best = std::max(best, w(p.wdf, format::decode_length(p.length))); }
			return best;
		};
		const std::size_t b = it.block_index_for(from);
		if (b >= it.blocks()) { return pairs_bound(it.info().impacts); }
		if (it.block_last(b) >= upto) { return pairs_bound(it.block_impacts_at(b)); }
		const std::size_t g = b / 32;
		if (it.group_last(g) >= upto) { return pairs_bound(it.group_impacts(g)); }
		return pairs_bound(it.info().impacts);
	}

	const inverted_plugin::reader* seg_;
	std::vector<format::term_info> infos_;  // unique terms
	std::vector<std::unique_ptr<postings_iterator>> terms_;
	std::vector<std::unique_ptr<positions_reader>> readers_;
	std::vector<slot> slots_, order_;
	std::vector<std::span<const std::uint32_t>> positions_;
	std::vector<ordinal_t> decoded_;  // the document positions_[u] belongs to
	std::vector<std::uint32_t> candidates_, counts_, need_, have_;
	std::vector<std::pair<std::uint32_t, std::size_t>> merged_;  // NEAR: (position, term)
	static constexpr std::size_t unread = ~std::size_t(0);
	std::vector<std::pair<std::span<const std::uint32_t>, std::size_t>> lists_;  // (positions, cursor or unread)
	std::vector<std::size_t> others_;  // the terms but the lead, rarest first
	std::vector<weight> term_weights_;
	std::uint32_t window_ = 0;
	weight weight_ = weight::bm25(*seg_, 1);
	std::uint64_t cost_ = ~std::uint64_t(0);
	std::uint32_t freq_ = 0;
	bool matched_ = false;
	ordinal_t checked_ = no_more_docs;   // the document matched_ belongs to
	ordinal_t freq_doc_ = no_more_docs;  // the document freq_ belongs to
	std::size_t lead_ = 0;
	ordinal_t doc_ = 0, window_end_ = no_more_docs;
	double bound_ = 0, min_ = 0;
	std::vector<std::uint8_t> started_;
};

// --- collectors --------------------------------------------------------------------------------

inline task::task<std::uint64_t> count_task(scorer& s, slice sl);

// The k best hits of seg by score (ties by docid), best first. With count, also the number
// of matches; a count known from statistics leaves the collection free to prune.
inline task::task<std::vector<hit>> top_k_task(const segment& seg, scorer& s, std::size_t k, std::uint64_t* count, double floor, slice sl) {
	if (k == 0) {
		if (count) { *count = co_await count_task(s, sl); }
		co_return std::vector<hit>{};
	}
	auto worse = [](const hit& a, const hit& b) { return a.score != b.score ? a.score > b.score : a.ord < b.ord; };
	if (count) {
		if (auto n = co_await s.exact_count(sl)) {
			*count = *n;
			count = nullptr;
		}
	}
	// A floor (a strictly lower bound on the k-th score, from other segments) prunes from
	// the start, and no hit at or below it is kept (a counted query too, where it counts apart
	// from scoring, so a floor above the k-th loses hits); the count stays exact.
	if (count && !s.counts_apart()) { floor = 0; }
	if (floor > 0 && !count) { s.set_min_competitive_score(floor); }
	top_collector c(k, count != nullptr, seg.core().doc_count());
	if (floor > 0) { c.seed(floor); }
	if (!seg.core().docid_ordered()) {  // ties read docids, and the threshold stays below the k-th score
		c.begin(seg);
		if (co_await s.collect_top_k(c, sl)) {
			if (count) { *count = c.count; }
			co_return c.finish();
		}
		std::uint64_t n = 0;
		double min = c.counting ? 0.0 : c.min_competitive();
		// A window of matches is a lambda of plain locals, which stay in registers; a coroutine
		// frame's variables would be reloaded and stored on every match.
		auto window = [&](ordinal_t d) {
			const std::uint64_t end = (std::uint64_t(d) | (window_ordinals - 1)) + 1;
			std::uint64_t seen = 0;
			double floor_now = min;
			for (; d != no_more_docs && d < end; d = s.next()) {
				++seen;
				if (c.counting && c.min_competitive() > 0 && s.current_bound() <= c.min_competitive()) { continue; }  // counted, cannot compete
				c.collect(d, s.score());
				if (!c.counting && c.min_competitive() != floor_now) { s.set_min_competitive_score(floor_now = c.min_competitive()); }
			}
			n += seen;
			min = floor_now;
			return d;
		};
		for (ordinal_t at = s.next(); at != no_more_docs;) {
			co_await sl.checkpoint();
			at = window(at);
		}
		if (count) { *count = n; }
		co_return c.finish();
	}
	if (co_await s.collect_top_k(c, sl)) {
		if (count) { *count = c.count; }
		co_return c.finish();
	}
	std::vector<hit> heap;
	std::uint64_t n = 0;
	const bool counted = count != nullptr;
	auto window = [&](ordinal_t d) {
		const std::uint64_t end = (std::uint64_t(d) | (window_ordinals - 1)) + 1;
		const std::size_t keep = k;
		const double bar = floor;
		std::uint64_t seen = 0;
		for (; d != no_more_docs && d < end; d = s.next()) {
			++seen;
			if (heap.size() == keep && counted && s.current_bound() <= heap.front().score) { continue; }  // counted, cannot compete
			double sc = s.score();
			if (bar > 0 && sc <= bar) { continue; }  // cannot enter the top k across segments
			if (heap.size() < keep) {
				heap.push_back({d, sc});
				std::push_heap(heap.begin(), heap.end(), worse);
				if (heap.size() == keep && !counted) { s.set_min_competitive_score(std::max(bar, equal_bound(heap.front().score))); }
			} else if (keep && sc > heap.front().score) {
				std::pop_heap(heap.begin(), heap.end(), worse);
				heap.back() = {d, sc};
				std::push_heap(heap.begin(), heap.end(), worse);
				if (!counted) { s.set_min_competitive_score(std::max(bar, equal_bound(heap.front().score))); }
			}
		}
		n += seen;
		return d;
	};
	for (ordinal_t at = s.next(); at != no_more_docs;) {
		co_await sl.checkpoint();
		at = window(at);
	}
	if (count) { *count = n; }
	std::sort(heap.begin(), heap.end(), worse);
	co_return heap;
}

// top_k_task run to completion on the calling thread.
inline std::vector<hit> top_k(const segment& seg, scorer& s, std::size_t k, std::uint64_t* count = nullptr, double floor = 0) {
	return run_unsliced(top_k_task(seg, s, k, count, floor, slice{}));
}

// The number of matches: exact when known, else counted in windows of 4,096 ordinals.
inline task::task<std::uint64_t> count_task(scorer& s, slice sl) {
	if (auto n = co_await s.exact_count(sl)) { co_return *n; }
	std::uint64_t n = 0, bits[64];
	for (ordinal_t d = s.next(); d != no_more_docs; d = s.doc()) {
		co_await sl.checkpoint();
		const ordinal_t base = d & ~ordinal_t(4095), end = base > no_more_docs - 4096 ? no_more_docs : base + 4096;
		std::fill(bits, bits + 64, 0);
		s.fill(base, end, bits);
		for (auto w : bits) { n += std::uint64_t(std::popcount(w)); }
	}
	co_return n;
}

// count_task run to completion on the calling thread.
inline std::uint64_t count(scorer& s) { return run_unsliced(count_task(s, slice{})); }

// Windows of 4,096 ordinals. Per window, each clause's bound over the window splits the
// clauses, lowest bound first, into non-essential ones (bounds summing to at most the
// minimum competitive score) and essential ones. Essential clauses add their scores into
// a dense array with a match bitset; each matched document then consults the non-
// essential clauses, highest bound first, while it can still compete. When counting, a
// fresh copy counts the matches from window bits (count()) and the scoring prunes as top-k
// does; without a copy, every clause is essential and every match is counted here.
inline task::task<bool> disjunction_scorer::collect_top_k(top_collector& c, slice sl) {
	if (started_) { co_return false; }
	bool count_here = c.counting;
	if (count_here) {
		if (auto copy = fresh()) {
			c.count += co_await count_task(*copy, sl);
			count_here = false;
		}
	}
	started_ = true;
	window_buffers buf(children_.size(), need_ > 1);
	for (auto& ch : children_) { ch->next(); }
	ordinal_t window_min = 0;
	// The window's work is a plain function: its locals stay in registers, which a coroutine
	// frame's would not.
	if (need_ > 1) {
		do { co_await sl.checkpoint(); } while (collect_window<true>(c, count_here, window_min, buf));
	} else {
		do { co_await sl.checkpoint(); } while (collect_window<false>(c, count_here, window_min, buf));
	}
	doc_ = no_more_docs;
	co_return true;
}

// Scores the window at or after window_min: false once no clause has a document left. Counted
// (need > 1): a document needs `need` clauses, so the tail (the need - 1 costliest clauses) is a
// non-essential set too, taken when it costs more than the bound prefix; each essential clause
// keeps its own match bits, and a document whose count cannot reach need is dropped unprobed.
template <bool Counted>
inline bool disjunction_scorer::collect_window(top_collector& c, bool count_here, ordinal_t& window_at, window_buffers& buf) {
	constexpr ordinal_t window = window_buffers::window;
	const std::size_t n = children_.size();
	double* const acc = buf.acc.data();
	double* const bound = buf.bound.data();
	std::size_t* const order = buf.order.data();
	std::uint64_t* const bits = buf.bits;
	double* const below = buf.below.data();
	ordinal_t window_min = window_at;  // a local, so it stays in a register across the virtual calls
	// Clauses that can still matter given the global bounds.
	const double min = count_here ? 0.0 : c.min_competitive();
	double prefix = 0;
	std::size_t global_from = 0;
	if (min > 0) {
		while (global_from < n && sum_upper(prefix + children_[global_from]->max_score_total(), global_from + 1) <= min) { prefix += children_[global_from++]->max_score_total(); }
	}
	// Every match holds a clause outside the tail, so with need > 1 those clauses start the window.
	ordinal_t first = no_more_docs;
	for (std::size_t i = Counted ? 0 : global_from; i < n; ++i) {
		if constexpr (Counted) {
			if (tail_[i]) { continue; }
		}
		if (children_[i]->doc() < window_min) { children_[i]->advance(window_min); }
		first = std::min(first, children_[i]->doc());
	}
	if (first == no_more_docs) { return false; }
	window_min = first;
	const ordinal_t window_max = window_min > no_more_docs - window ? no_more_docs - 1 : window_min + window - 1;
	// Per-window split.
	for (std::size_t i = 0; i < n; ++i) {
		order[i] = i;
		bound[i] = i < global_from ? children_[i]->max_score_total() : children_[i]->max_score(window_min, window_max);
	}
	std::size_t essential = 0;
	if (min > 0) {
		std::sort(order, order + n, [&](std::size_t a, std::size_t b) { return bound[a] < bound[b]; });
		double sum = 0;
		while (essential < n && sum_upper(sum + bound[order[essential]], essential + 1) <= min) { sum += bound[order[essential++]]; }
		if (essential == n) {  // nothing in this window can compete
			window_at = window_min = window_max + 1;
			return window_max != no_more_docs - 1;
		}
	}
	[[maybe_unused]] std::uint64_t* const own = buf.own.data();
	if constexpr (Counted) {
		std::uint64_t prefix_cost = 0;
		for (std::size_t e = 0; e < essential; ++e) { prefix_cost += children_[order[e]]->cost(); }
		if (prefix_cost <= tail_cost_) {
			// The tail first, lowest bound first, so the probes below take the highest first.
			std::sort(order, order + n, [&](std::size_t a, std::size_t b) { return tail_[a] != tail_[b] ? tail_[a] > tail_[b] : bound[a] < bound[b]; });
			essential = need_ - 1;
		}
	}
	std::fill(bits, bits + window / 64, 0);
	for (std::size_t e = essential; e < n; ++e) {
		auto& ch = children_[order[e]];
		if (ch->doc() < window_min) { ch->advance(window_min); }
		if constexpr (Counted) {
			std::uint64_t* const mine = own + order[e] * (window / 64);
			std::fill(mine, mine + window / 64, 0);
			if (ch->doc() <= window_max) { ch->score_window(window_min, window_max + 1, acc + order[e] * window, mine); }
			for (std::size_t w = 0; w < window / 64; ++w) { bits[w] |= mine[w]; }
		} else {
			if (ch->doc() <= window_max) { ch->score_window(window_min, window_max + 1, acc + order[e] * window, bits); }
		}
	}
	// Bounds of the non-essential clauses below each one, summed rather than subtracted
	// so rounding never understates what remains.
	std::fill(below, below + essential + 1, 0.0);
	for (std::size_t e = 0; e < essential; ++e) { below[e + 1] = below[e] + bound[order[e]]; }
	for (std::size_t w = 0; w < window / 64; ++w) {
		for (std::uint64_t word = bits[w]; word; word &= word - 1) {
			const ordinal_t i = ordinal_t(w * 64 + std::size_t(std::countr_zero(word)));
			const ordinal_t d = window_min + i;
			// Each clause's score lands in parts_ by its given position; the running
			// sum only bounds what remains.
			double score = 0;
			[[maybe_unused]] std::size_t held = 0;
			for (std::size_t e = essential; e < n; ++e) {
				double& a = acc[order[e] * window + i];
				score += parts_[rank_[order[e]]] = a;
				a = 0;
				if constexpr (Counted) { held += (own[order[e] * (window / 64) + w] >> (i & 63)) & 1; }
			}
			if constexpr (Counted) {
				if (held + essential < need_) { continue; }
			} else {
				if (count_here) { ++c.count; }
			}
			bool competes = true;
			for (std::size_t e = essential; e-- > 0;) {
				if constexpr (Counted) {
					if (held + e + 1 < need_) {
						competes = false;
						break;
					}
				}
				if (const double now = c.min_competitive(); !count_here && now > 0 && sum_upper(score + below[e + 1], n) <= now) {
					competes = false;
					break;
				}
				auto& ch = children_[order[e]];
				if (ch->doc() < d) { ch->advance(d); }
				const double v = ch->doc() == d ? ch->score() : 0.0;
				score += parts_[rank_[order[e]]] = v;
				if constexpr (Counted) { held += ch->doc() == d; }
			}
			if constexpr (Counted) {
				competes = competes && held >= need_;
				if (competes && count_here) { ++c.count; }
			}
			if (competes) { c.collect(d, sum_parts()); }
		}
	}
	window_at = window_max + 1;
	return window_max != no_more_docs - 1;
}

inline task::task<std::optional<std::uint64_t>> exclusion_scorer::exact_count(slice sl) {
	// Only term minus term: anything else counts faster in one pass than through
	// |include| - |include and exclude|.
	if (!dynamic_cast<term_scorer*>(in_.get()) || !dynamic_cast<term_scorer*>(ex_.get())) { co_return std::nullopt; }
	auto n = co_await in_->exact_count(sl);
	if (!n) { co_return std::nullopt; }
	auto i = in_->fresh(), e = ex_->fresh();
	if (!i || !e) { co_return std::nullopt; }
	std::vector<scorer_ptr> both;
	both.push_back(std::move(i));
	both.push_back(std::move(e));
	conjunction_scorer common(std::move(both));
	co_return *n - co_await count_task(common, sl);
}

inline task::task<std::optional<std::uint64_t>> disjunction_scorer::exact_count(slice sl) {
	if (need_ > 1) { co_return std::nullopt; }
	std::vector<std::uint64_t> counts;
	for (auto& c : children_) {
		auto n = co_await c->exact_count(sl);
		if (n && c->matches_all()) { co_return n; }
		if (n) { counts.push_back(*n); }
	}
	if (children_.size() != 2 || counts.size() != 2) { co_return std::nullopt; }
	auto a = children_[0]->fresh(), b = children_[1]->fresh();
	if (!a || !b) { co_return std::nullopt; }
	std::vector<scorer_ptr> both;
	both.push_back(std::move(a));
	both.push_back(std::move(b));
	conjunction_scorer and_(std::move(both));
	co_return counts[0] + counts[1] - co_await count_task(and_, sl);
}

}  // namespace prospect
