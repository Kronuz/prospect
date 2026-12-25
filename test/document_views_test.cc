// A document's bytes are borrowed until apply returns (docs/mechanisms/document-views.md): every
// byte and array of each transaction's documents is overwritten and freed as apply returns. An
// inverting index (flush_threads = 1) and one holding its documents whole (flush_threads = 2)
// then digest, read and flush what a reference index does from the same documents kept alive,
// and apply leaves the caller's documents as it found them. Run under ASan, a read of a freed
// byte fails the run.
#include "owned_document.hh"
#include "text_field.hh"
#include "prospect/index.hh"
#include "faultlab/faultfs.h"
#include "strata/core/command.hh"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace faultlab = kronuz::faultlab;
using namespace prospect;

static int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); if (++failures > 20) std::exit(1); } \
	} while (0)

namespace {

const std::array<char, 16> uuid = {'d', 'o', 'c', '-', 'v', 'i', 'e', 'w', 's'};

std::vector<strata::field_declaration> declarations() {
	auto f = text_fields();
	f.push_back({"title", strata::field_role::indexed, strata::field_postings::positions, false});
	return f;
}

const char* const words[] = {"a", "b", "rare", "the", "of", "octopus", "eightbyt", "a-word-past-the-short-string-size"};

// A document of the text field's terms, its tokens or its split text, a title's terms, values and
// a stored record.
owned_document random_document(std::mt19937_64& r, const std::string& key) {
	owned_document d;
	d.key = key;
	auto& text = d.field();
	switch (r() % 3) {
	case 0: {
		std::uint32_t pos = 0;
		for (const char* w : words) {
			if (r() % 3) { continue; }
			owned_term& t = text.terms.emplace_back(owned_term{w, 1 + std::uint32_t(r() % 3), {}});
			for (std::uint32_t k = 0; k < t.wdf; ++k) { t.positions.push_back(pos += 1 + std::uint32_t(r() % 3)); }
			text.length += t.wdf;
		}
		break;
	}
	case 1: {
		std::uint32_t pos = 0;
		for (int n = int(r() % 12); n >= 0; --n) {
			const std::string_view w = words[r() % std::size(words)];
			if (!text.text.empty()) { text.text += ' '; }
			text.tokens.push_back({std::uint32_t(text.text.size()), std::uint32_t(w.size()), ++pos});
			text.text += w;
		}
		text.length = pos;
		break;
	}
	default:
		for (int n = int(r() % 12); n >= 0; --n) { text.text += std::string(1 + r() % 2, ' ') + words[r() % std::size(words)]; }
		text.split_text = true;
	}
	if (r() % 2) {
		auto& title = d.field(strata::field_ref::declared(1));
		if (r() % 3 == 0) { title.terms.push_back({"", 1, {1}}); }  // the empty term: a view with no data
		title.terms.push_back({"t" + std::to_string(r() % 9), 1, {1}});
		title.length = 1;
	}
	for (std::uint32_t slot = 1; slot < 4; ++slot) {
		if (r() % 2) { d.set(slot, std::string(r() % 40, char('a' + slot))); }
	}
	if (r() % 3) { d.stored = "s" + key + std::string(r() % 300, 'x'); }
	return d;
}

// A transaction of one to three operations, its documents' bytes in its own storage.
std::unique_ptr<transaction> random_transaction(std::mt19937_64& r) {
	auto t = std::make_unique<transaction>();
	t->fields = declarations();
	for (int n = 1 + int(r() % 3); n > 0; --n) {
		operation& o = t->ops.emplace_back();
		const std::string key = "Q" + std::to_string(r() % 80);
		switch (r() % 8) {
		case 0:
			o.type = operation::delete_key;
			o.key = t->storage.copy(key);
			break;
		case 1:
			o.type = operation::set_meta;
			o.meta_key = t->storage.copy("m" + std::to_string(r() % 3));
			o.meta_value = t->storage.copy(std::string(r() % 50, 'v'));
			break;
		default:
			o.type = operation::replace_key;
			o.doc = random_document(r, key).view(t->storage);
			o.key = o.doc.key;
			if (r() % 10 == 0) { o.expected_version = r() % 3; }  // a rejected transaction now and then
		}
	}
	return t;
}

template <class T>
void spoil(std::span<const T> s) {
	if (!s.empty()) { std::memset(const_cast<T*>(s.data()), 0xA5, s.size_bytes()); }
}
void spoil(std::string_view s) {
	if (!s.empty()) { std::memset(const_cast<char*>(s.data()), 0x5A, s.size()); }
}
// Overwrites every byte and array the transaction's views point at, then frees them.
void poison(std::unique_ptr<transaction>& t) {
	for (const operation& o : t->ops) {
		spoil(o.key), spoil(o.meta_key), spoil(o.meta_value);
		spoil(o.doc.key), spoil(o.doc.stored);
		for (const auto& f : o.doc.fields) {
			spoil(f.text);
			spoil(f.tokens);
			for (const auto& e : f.terms) { spoil(e.term), spoil(e.positions); }
			spoil(f.terms);
		}
		spoil(o.doc.fields);
		for (const auto& v : o.doc.values) { spoil(v.bytes); }
		spoil(o.doc.values);
	}
	t.reset();
}

std::map<std::string, std::string> seg_files(const faultlab::filesystem& fs) {
	std::map<std::string, std::string> out;
	for (const auto& n : fs.list()) {
		if (n.starts_with("seg-")) { out[n] = std::string(fs.view(n)); }
	}
	return out;
}

}  // namespace

int main() {
	for (std::size_t threads : {std::size_t(1), std::size_t(2)}) {
		for (std::uint64_t seed = 1; seed <= 4; ++seed) {
			index::options ref_opts, opts;
			ref_opts.keyed = opts.keyed = true;
			ref_opts.identity_seed = opts.identity_seed = 7;  // the files compare byte for byte (F13-R41)
			ref_opts.auto_merge = opts.auto_merge = false;
			opts.flush_threads = threads;
			opts.flush_min_docs = threads > 1 ? std::size_t(1) << 30 : opts.flush_min_docs;  // whole records stay until a refresh
			faultlab::filesystem fs, ref_fs;
			faultlab::io io(fs), ref_io(ref_fs);
			auto ix = index::create(io, opts, uuid), ref = index::create(ref_io, ref_opts, uuid);
			std::mt19937_64 r(seed);
			std::vector<std::unique_ptr<transaction>> kept_alive;  // the reference's documents
			for (int round = 0; round < 4; ++round) {
				for (int i = 0; i < 150; ++i) {
					const std::uint64_t at = r();
					std::mt19937_64 gen(at), again(at);
					auto t = random_transaction(gen);
					kept_alive.push_back(random_transaction(again));
					const std::string before = strata::command::encode(*t);
					const auto v = ix.apply(*t, {});
					CHECK(strata::command::encode(*t) == before);  // apply left the caller's documents as they were
					poison(t);
					const auto w = ref.apply(*kept_alive.back(), {});
					CHECK(v.result == w.result && v.docids == w.docids && v.versions == w.versions);
				}
				CHECK(ix.digest() == ref.digest());
				for (int k = 0; k < 80; ++k) {
					const std::string key = "Q" + std::to_string(k);
					CHECK(ix.get(key) == ref.get(key));
				}
				if (round % 2) { ix.refresh(), ref.refresh(); }
				CHECK(ix.digest() == ref.digest());
			}
			ix.commit(), ref.commit();
			CHECK(seg_files(fs) == seg_files(ref_fs));
			CHECK(ix.digest() == ref.digest());
			ix.force_merge(), ref.force_merge();
			ix.commit(), ref.commit();
			CHECK(seg_files(fs) == seg_files(ref_fs));
		}
	}
	std::printf("%s\n", failures ? "document_views: FAILED" : "document_views: ok");
	return failures ? 1 : 0;
}
