// Unreliable media (docs/design/media-faults.md): reads that fail or return flipped bits,
// once (transient) or always (sticky), at offsets across every file of an index.
//   - A transient fault anywhere heals: the open retries the file, or a search meets
//     corrupt_segment and heal() reads the segment again; the digest equals the
//     undamaged one.
//   - A sticky fault fails the open, reports the segment damaged through heal(), or lands
//     in bytes nothing reads. The digest is never wrong: it equals the undamaged one or
//     the read throws.
//   - A segment damaged for good is recovered from a retained predecessor that does not
//     name it (recover --to).
#include "owned_document.hh"
#include "text_field.hh"
#include "prospect/index.hh"
#include "faultlab/faultfs.h"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>

namespace faultlab = kronuz::faultlab;

static int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); if (++failures > 30) std::exit(1); } \
	} while (0)

using namespace prospect;

static const std::array<char, 16> uuid = {'s', 't', 'r', 'a', 't', 'a', '-', 'm', 'e', 'd', 'i', 'a'};

static operation add(const std::string& key, const std::string& body) {
	operation o;
	o.type = operation::add;
	owned_document d;
	d.key = key;
	std::uint32_t pos = 0;
	for (std::size_t i = 0; i < body.size(); i += 3) { d.field().terms.push_back({body.substr(i, 3), 1, {++pos}}); }
	d.length = pos;
	d.stored = body;
	o.doc = kept(d);
	return o;
}
static operation erase(const std::string& key) {
	operation o;
	o.type = operation::delete_key;
	o.key = kept(key);
	return o;
}
static transaction tx(std::vector<operation> ops) {
	transaction t;
	t.fields = text_fields();
	t.ops = std::move(ops);
	return t;
}

// The digest, healing once if a search meets a damaged region; nullopt when the damage
// is on the medium too.
static std::optional<std::uint64_t> read_digest(prospect::index& ix, bool& healed) {
	try {
		return ix.digest();
	} catch (const corrupt_segment&) {
	}
	healed = true;
	if (!ix.heal().empty()) { return std::nullopt; }
	return ix.digest();
}

int main() {
	prospect::index::options keyed;
	keyed.keyed = true;
	keyed.retained_predecessors = 2;  // the head is recovered from a predecessor that does not name the damaged segment
	faultlab::filesystem fs;
	faultlab::io io(fs);
	{
		auto ix = prospect::index::create(io, keyed, uuid);
		for (int s = 0; s < 3; ++s) {
			std::vector<operation> ops;
			for (int i = 0; i < 40; ++i) {
				const int k = s * 40 + i;
				ops.push_back(add("Q" + std::to_string(k), "doc" + std::to_string(k) + "alphabetagammadelta" + std::to_string(k * 7919)));
			}
			ix.apply(tx(ops), {});
			ix.refresh();
		}
		ix.apply(tx({erase("Q3"), erase("Q50"), erase("Q99")}), {});
		operation m;
		m.type = operation::set_meta;
		m.meta_key = "schema";
		m.meta_value = kept(std::string(300, 's'));
		ix.apply(tx({m}), {});
		ix.commit();
	}
	std::uint64_t reference;
	{
		auto ix = prospect::index::open(io, keyed);
		reference = ix.digest();
	}
	std::vector<std::string> names;
	for (const auto& n : fs.list()) {
		if (index_detail::parse_name(n)) { names.push_back(n); }
	}
	std::size_t transient = 0, open_retries = 0, heals = 0;
	std::size_t sticky = 0, sticky_open_failed = 0, sticky_damaged = 0, sticky_unread = 0, log_offsets = 0;
	for (const auto& name : names) {
		const std::uint64_t size = fs.view(name).size();
		const std::uint64_t stride = std::max<std::uint64_t>(1, size / 48);
		// A segment's frozen prefix byte by byte (format-13.md F2), then a stride over the rest; the
		// manifest log byte by byte (manifest-log T4 case 8).
		const bool log = index_detail::parse_name(name)->type == index_detail::parsed_name::manifest;
		const std::uint64_t prefix = log ? size : name.starts_with("seg-") ? std::min<std::uint64_t>(strata::format::prefix_size, size) : 0;
		if (log) { log_offsets += size; }
		std::vector<std::uint64_t> offsets;
		for (std::uint64_t at = 0; at < prefix; ++at) { offsets.push_back(at); }
		for (std::uint64_t at = 0; at < size; at += stride) {
			if (at >= prefix) { offsets.push_back(at); }
		}
		for (const std::uint64_t at : offsets) {
			for (faultlab::media kind : {faultlab::media::bit_flip, faultlab::media::read_error}) {
				// Transient: the medium returns the right bytes on the next read.
				fs.clear_faults();
				fs.add_media_fault(name, kind, at, at + 1, 1);
				try {
					++transient;
					auto ix = prospect::index::open(io, keyed);
					bool healed = false;
					const auto d = read_digest(ix, healed);
					CHECK(d && *d == reference);
					if (!d || *d != reference) { std::fprintf(stderr, "  transient %s at %llu of %s\n", kind == faultlab::media::bit_flip ? "flip" : "EIO", (unsigned long long)at, name.c_str()); }
					open_retries += ix.media_retries() && !healed;
					heals += healed;
				} catch (const std::exception& e) {
					CHECK(false);
					std::fprintf(stderr, "  transient %s at %llu of %s: %s\n", kind == faultlab::media::bit_flip ? "flip" : "EIO", (unsigned long long)at, name.c_str(), e.what());
				}
				// Sticky: the medium is damaged for good.
				fs.clear_faults();
				fs.add_media_fault(name, kind, at, at + 1, 0);
				++sticky;
				try {
					auto ix = prospect::index::open(io, keyed);
					bool healed = false;
					const auto d = read_digest(ix, healed);
					if (!d) {
						++sticky_damaged;
					} else {
						CHECK(*d == reference);  // never a wrong answer
						++sticky_unread;
					}
					// A merge reads every key and every posting: it fails only as corruption
					// (condition 16), never with another library's error.
					try {
						ix.force_merge(1);
					} catch (const corrupt_segment&) {
					} catch (const corrupt_index&) {
					} catch (const std::exception& e) {
						CHECK(false);
						std::fprintf(stderr, "  merge over sticky %s at %llu of %s: %s\n", kind == faultlab::media::bit_flip ? "flip" : "EIO", (unsigned long long)at, name.c_str(), e.what());
					}
				} catch (const corrupt_index&) {
					++sticky_open_failed;
				} catch (const corrupt_segment&) {
					++sticky_open_failed;
				} catch (const std::exception& e) {
					CHECK(false);
					std::fprintf(stderr, "  sticky %s at %llu of %s: %s\n", kind == faultlab::media::bit_flip ? "flip" : "EIO", (unsigned long long)at, name.c_str(), e.what());
				}
			}
		}
	}
	fs.clear_faults();
	CHECK(transient > 200 && open_retries > 0 && heals > 0 && sticky_open_failed > 0 && sticky_damaged > 0);
	CHECK(log_offsets > 0);
	std::printf("  %zu files, %zu offsets of the manifest log byte by byte\n", names.size(), log_offsets);
	std::printf("  transient: %zu faults, all healed (%zu by the open's retry, %zu by heal())\n", transient, open_retries, heals);
	std::printf("  sticky: %zu faults: %zu failed the open, %zu reported damaged by heal(), %zu in bytes nothing reads\n", sticky, sticky_open_failed,
		sticky_damaged, sticky_unread);
	// A segment damaged for good: the head fails, a retained predecessor that does not
	// name it opens with the same content.
	{
		std::uint64_t before;
		{
			auto ix = prospect::index::open(io, keyed);
			before = ix.manifest().generation;
			ix.force_merge(1);
			ix.commit();
			CHECK(ix.digest() == reference);
		}
		std::string merged;
		{
			auto ix = prospect::index::open(io, keyed);
			merged = index_detail::segment_name(ix.manifest().segments.begin()->first);
		}
		// A byte in the middle of the postings, which every digest reads.
		std::uint64_t at = 0;
		{
			const std::string_view file = fs.view(merged);
			for (const auto& e : strata::format::decode_toc(file, strata::format::decode_footer(file))) {
				if (e.kind == strata::format::section::postings) { at = e.offset + e.length / 2; }
			}
		}
		CHECK(at != 0);
		fs.add_media_fault(merged, faultlab::media::bit_flip, at, at + 1, 0);
		bool head_failed = false;
		try {
			auto ix = prospect::index::open(io, keyed);
			bool healed = false;
			head_failed = !read_digest(ix, healed);
		} catch (const corrupt_index&) {
			head_failed = true;
		} catch (const corrupt_segment&) {
			head_failed = true;
		}
		CHECK(head_failed);
		auto ix = prospect::index::open(io, keyed, before);
		CHECK(ix.digest() == reference);
	}
	std::printf("media: %s\n", failures ? "FAILED" : "ok");
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
