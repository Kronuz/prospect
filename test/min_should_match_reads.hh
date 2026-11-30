// A scorer wrapper that counts the postings its child reads: each document it steps to (next,
// advance) and each match it scores into a window (score_window). Shared by
// min_should_match_test and bench/quick/min_should_match_bench.
#pragma once

#include "prospect/search.hh"

#include <bit>
#include <cstdint>

namespace prospect::testing {

class counting_reads final : public scorer {
public:
	counting_reads(scorer_ptr s, std::uint64_t& reads) : s_(std::move(s)), reads_(&reads) {}
	ordinal_t doc() const noexcept override { return s_->doc(); }
	ordinal_t next() override { return ++*reads_, s_->next(); }
	ordinal_t advance(ordinal_t t) override { return ++*reads_, s_->advance(t); }
	std::uint64_t cost() const noexcept override { return s_->cost(); }
	double score() override { return s_->score(); }
	double max_score(ordinal_t f, ordinal_t u) override { return s_->max_score(f, u); }
	ordinal_t block_end(ordinal_t t) override { return s_->block_end(t); }
	double max_score_total() const noexcept override { return s_->max_score_total(); }
	std::size_t score_terms() const noexcept override { return s_->score_terms(); }
	void score_window(ordinal_t base, ordinal_t end, double* acc, std::uint64_t* bits) override {
		std::uint64_t own[64] = {};  // its own bits: the shared ones may hold other clauses' matches
		s_->score_window(base, end, acc, own);
		for (std::size_t w = 0; w < 64; ++w) {
			*reads_ += std::uint64_t(std::popcount(own[w]));
			bits[w] |= own[w];
		}
	}

private:
	scorer_ptr s_;
	std::uint64_t* reads_;
};

}  // namespace prospect::testing
