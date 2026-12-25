// Documents that own their bytes, for the tests and benches that build them piece by piece. The
// search layout's documents are views borrowed until apply returns (docs/mechanisms/document-views.md):
// view(s) copies one, its bytes and its arrays, into a view_storage, usually the transaction's own
// (`t.storage`), so the transaction carries everything its views point at.
#pragma once

#include "prospect/index.hh"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct owned_term {
	std::string term;
	std::uint32_t wdf = 1;
	std::vector<std::uint32_t> positions;
};

struct owned_field {
	strata::field_ref field;
	std::vector<owned_term> terms;
	std::uint32_t length = 0;
	std::string text;
	std::vector<prospect::text_token> tokens;
	bool split_text = false, checked = false;
};

struct owned_value {
	std::uint32_t slot = 0;
	std::string bytes;
};

namespace owned_detail {
template <class T>
std::span<const T> copy(strata::view_storage& s, std::span<const T> from) {
	const std::span<T> to = s.take<T>(from.size());
	std::copy(from.begin(), from.end(), to.begin());
	return to;
}
}  // namespace owned_detail

struct owned_document {
	std::string key, stored;
	std::vector<owned_field> fields;
	std::optional<std::uint32_t> length;
	std::vector<owned_value> values;

	// The part naming `ref`, added empty when absent.
	owned_field& field(strata::field_ref ref = strata::field_ref::declared(0)) {
		for (auto& f : fields) {
			if (f.field == ref) { return f; }
		}
		fields.emplace_back();
		fields.back().field = ref;
		return fields.back();
	}
	// The same without adding: an empty part when the document has none for `ref`.
	const owned_field& field(strata::field_ref ref = strata::field_ref::declared(0)) const {
		static const owned_field none;
		for (const auto& f : fields) {
			if (f.field == ref) { return f; }
		}
		return none;
	}
	// Sets the slot's value, replacing an earlier one, keeping slot order.
	void set(std::uint32_t slot, std::string bytes) {
		auto it = std::lower_bound(values.begin(), values.end(), slot, [](const owned_value& v, std::uint32_t s) { return v.slot < s; });
		if (it != values.end() && it->slot == slot) {
			it->bytes = std::move(bytes);
		} else {
			values.insert(it, owned_value{slot, std::move(bytes)});
		}
	}

	// The document as views, every byte and array copied into `s`.
	prospect::document view(strata::view_storage& s) const {
		prospect::document d;
		d.key = s.copy(key);
		d.stored = s.copy(stored);
		d.length = length;
		const std::span<prospect::inverted_plugin::field_part> parts = s.take<prospect::inverted_plugin::field_part>(fields.size());
		for (std::size_t i = 0; i < fields.size(); ++i) {
			const owned_field& f = fields[i];
			prospect::inverted_plugin::field_part& p = parts[i];
			p.field = f.field;
			p.length = f.length;
			p.text = s.copy(f.text);
			p.tokens = owned_detail::copy<prospect::text_token>(s, f.tokens);
			p.split_text = f.split_text;
			p.checked = f.checked;
			const std::span<prospect::term_entry> terms = s.take<prospect::term_entry>(f.terms.size());
			for (std::size_t j = 0; j < f.terms.size(); ++j) {
				terms[j] = {s.copy(f.terms[j].term), f.terms[j].wdf, owned_detail::copy<std::uint32_t>(s, f.terms[j].positions)};
			}
			p.terms = terms;
		}
		d.fields = parts;
		const std::span<prospect::slot_value> vs = s.take<prospect::slot_value>(values.size());
		for (std::size_t i = 0; i < values.size(); ++i) { vs[i] = {values[i].slot, s.copy(values[i].bytes)}; }
		d.values = vs;
		return d;
	}
};

// The owned copy of a view document.
inline owned_document owned(const prospect::document& d) {
	owned_document o;
	o.key = d.key;
	o.stored = d.stored;
	o.length = d.length;
	for (const auto& f : d.fields) {
		owned_field& g = o.fields.emplace_back();
		g.field = f.field;
		g.length = f.length;
		g.text = f.text;
		g.tokens.assign(f.tokens.begin(), f.tokens.end());
		g.split_text = f.split_text;
		g.checked = f.checked;
		for (const auto& t : f.terms) { g.terms.push_back({std::string(t.term), t.wdf, {t.positions.begin(), t.positions.end()}}); }
	}
	for (const auto& v : d.values) { o.values.push_back({v.slot, std::string(v.bytes)}); }
	return o;
}

// Storage kept for the process, for operations built before their transaction.
namespace owned_detail {
inline std::mutex kept_mu;
inline strata::view_storage kept_bytes(std::size_t(1) << 20);
}  // namespace owned_detail
inline std::string_view kept(std::string_view s) {
	const std::lock_guard lock(owned_detail::kept_mu);
	return owned_detail::kept_bytes.copy(s);
}
inline prospect::document kept(const owned_document& d) {
	const std::lock_guard lock(owned_detail::kept_mu);
	return d.view(owned_detail::kept_bytes);
}
