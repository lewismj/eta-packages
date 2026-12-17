#include "eta/highs/highs_values.h"

#include "eta/runtime/numeric_value.h"
#include "eta/runtime/string_view.h"
#include "eta/runtime/types/cons.h"
#include "eta/runtime/types/vector.h"

#include <cmath>
#include <limits>

namespace eta::highs_sidecar {

namespace nb = eta::runtime::nanbox;
namespace types = eta::runtime::types;
using eta::runtime::memory::heap::ObjectKind;

namespace {

[[noreturn]] void wrong(const std::string& what, const std::string& expected) {
    throw ModelError(ErrorKind::Invalid, what + " should be " + expected);
}

bool is_object(const LispVal value) {
    return nb::ops::is_boxed(value) && nb::ops::tag(value) == nb::Tag::HeapObject;
}

const types::Cons* cons_of(const RuntimeBinding& rt, const LispVal value) {
    if (!is_object(value)) return nullptr;
    return rt.heap->try_get_as<ObjectKind::Cons, types::Cons>(nb::ops::payload(value));
}

const types::Vector* vector_of(const RuntimeBinding& rt, const LispVal value) {
    if (!is_object(value)) return nullptr;
    return rt.heap->try_get_as<ObjectKind::Vector, types::Vector>(nb::ops::payload(value));
}

} // namespace

std::vector<LispVal> elements(const RuntimeBinding& rt, const LispVal value,
                              const std::string& what) {
    if (const auto* vec = vector_of(rt, value)) {
        return {vec->elements.begin(), vec->elements.end()};
    }
    std::vector<LispVal> out;
    LispVal rest = value;
    while (rest != nb::Nil) {
        const auto* cons = cons_of(rt, rest);
        if (cons == nullptr) wrong(what, "a list or a vector");
        out.push_back(cons->car);
        rest = cons->cdr;
    }
    return out;
}

bool is_vector(const RuntimeBinding& rt, const LispVal value) {
    return vector_of(rt, value) != nullptr;
}

std::optional<std::pair<LispVal, LispVal>> as_pair(const RuntimeBinding& rt,
                                                   const LispVal value) {
    const auto* cons = cons_of(rt, value);
    if (cons == nullptr) return std::nullopt;
    return std::pair(cons->car, cons->cdr);
}

double number(const RuntimeBinding& rt, const LispVal value, const std::string& what) {
    const auto n = eta::runtime::classify_numeric(value, *rt.heap);
    if (!n.is_valid() || !std::isfinite(n.as_double())) wrong(what, "a number");
    return n.as_double();
}

double limit(const RuntimeBinding& rt, const LispVal value, const double none,
             const std::string& what) {
    if (value == nb::False) return none;
    const auto n = eta::runtime::classify_numeric(value, *rt.heap);
    if (!n.is_valid() || std::isnan(n.as_double())) wrong(what, "a number, or #f for none");
    return n.as_double();
}

int index(const RuntimeBinding& rt, const LispVal value, const std::string& what) {
    const auto n = eta::runtime::classify_numeric(value, *rt.heap);
    if (!n.is_fixnum() || n.int_val < 0 || n.int_val > (std::numeric_limits<int>::max)()) {
        wrong(what, "a whole number from 0");
    }
    return static_cast<int>(n.int_val);
}

std::vector<double> numbers(const RuntimeBinding& rt, const LispVal value,
                            const std::string& what) {
    std::vector<double> out;
    for (const LispVal element : elements(rt, value, what)) {
        out.push_back(number(rt, element, "each of " + what));
    }
    return out;
}

std::vector<int> indices(const RuntimeBinding& rt, const LispVal value, const std::string& what) {
    std::vector<int> out;
    for (const LispVal element : elements(rt, value, what)) {
        out.push_back(index(rt, element, "each of " + what));
    }
    return out;
}

std::optional<std::string> text_of(const RuntimeBinding& rt, const LispVal value) {
    if (!nb::ops::is_boxed(value)) return std::nullopt;
    if (nb::ops::tag(value) == nb::Tag::Symbol) {
        const auto name = rt.intern_table->get_string(nb::ops::payload(value));
        return name ? std::optional<std::string>(*name) : std::nullopt;
    }
    if (nb::ops::tag(value) == nb::Tag::String) {
        const auto view = eta::runtime::StringView::try_from(value, *rt.intern_table);
        return view ? std::optional<std::string>(view->view()) : std::nullopt;
    }
    return std::nullopt;
}

std::string text(const RuntimeBinding& rt, const LispVal value, const std::string& what) {
    auto out = text_of(rt, value);
    if (!out || out->empty()) wrong(what, "a string or a symbol");
    return std::move(*out);
}

LispVal ValueBuilder::real_or_false(const std::optional<double> value) {
    return value && std::isfinite(*value) ? real(*value) : nb::False;
}

LispVal ValueBuilder::reals(const std::vector<double>& values) {
    std::vector<LispVal> out;
    out.reserve(values.size());
    for (const double value : values) out.push_back(real(value));
    return vector(std::move(out));
}

LispVal ValueBuilder::list(const std::vector<LispVal>& values) {
    LispVal out = nb::Nil;
    for (auto it = values.rbegin(); it != values.rend(); ++it) out = cons(*it, out);
    return out;
}

LispVal ValueBuilder::hash_map(const std::vector<std::pair<std::string_view, LispVal>>& entries) {
    namespace table = eta::runtime::hash_table;
    std::vector<std::pair<LispVal, LispVal>> keyed;
    for (const auto& [key, value] : entries) keyed.emplace_back(symbol(key), value);
    auto map = table::build_from_entries(*rt_.heap, *rt_.intern_table, keyed,
                                         table::process_seed(), "highs");
    if (!map) throw EtaError{std::move(map.error())};
    return keep(take(
        eta::runtime::memory::factory::make_hash_map(*rt_.heap, std::move(*map))));
}

} // namespace eta::highs_sidecar
