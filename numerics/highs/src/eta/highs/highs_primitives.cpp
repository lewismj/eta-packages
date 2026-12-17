#include "eta/highs/highs_primitives.h"

#include "eta/highs/highs_model.h"
#include "eta/highs/highs_values.h"
#include "eta/runtime/types/primitive.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace eta::highs_sidecar {

namespace {

using PrimitiveArgs = eta::runtime::types::PrimitiveArgs;
using PrimitiveFunc = eta::runtime::types::PrimitiveFunc;
using PrimitiveResult = std::expected<LispVal, RuntimeError>;
namespace nb = eta::runtime::nanbox;

constexpr double kInfinity = std::numeric_limits<double>::infinity();

// ---------------------------------------------------------------------------
// The model as an Eta value

extern "C" void destroy_model(void* user_data) { delete static_cast<Model*>(user_data); }

constexpr EtaNativeObjectVTable kModelVTable{
    .type_name = "highs-model",
    .destroy = &destroy_model,
    .trace = nullptr,
    .display = nullptr,
};

Model* model_or_null(const RuntimeBinding& rt, const LispVal value) {
    return static_cast<Model*>(rt.get_native_object(rt.context, value, &kModelVTable));
}

Model& model(const RuntimeBinding& rt, const LispVal value) {
    Model* found = model_or_null(rt, value);
    if (found == nullptr) {
        throw ModelError(ErrorKind::Invalid, "the first argument should be a model");
    }
    return *found;
}

LispVal box(const RuntimeBinding& rt, std::unique_ptr<Model> made) {
    std::uint64_t value = 0;
    if (rt.alloc_native_object(rt.context, &kModelVTable, made.get(), &value)
        != ETA_NATIVE_STATUS_OK) {
        throw ModelError(ErrorKind::Solver, "no room for another model");
    }
    made.release();
    return value;
}

// ---------------------------------------------------------------------------
// Pieces of a problem

constexpr std::array<std::string_view, 4> kTypes{"continuous", "integer", "semi-continuous",
                                                 "semi-integer"};
constexpr std::array<std::string_view, 5> kBasis{"lower", "basic", "upper", "zero", "nonbasic"};

template <std::size_t N>
int named(const RuntimeBinding& rt, const LispVal value,
          const std::array<std::string_view, N>& names, const std::string& what) {
    const auto given = text_of(rt, value);
    if (given) {
        const auto at = std::ranges::find(names, std::string_view(*given));
        if (at != names.end()) return static_cast<int>(at - names.begin());
    }
    std::string expected;
    for (const auto name : names) expected += (expected.empty() ? "" : ", ") + std::string(name);
    throw ModelError(ErrorKind::Invalid, what + " should be one of " + expected);
}

std::string optional_name(const RuntimeBinding& rt, const std::vector<LispVal>& fields,
                          const std::size_t at) {
    if (at >= fields.size() || fields[at] == nb::False) return {};
    return text(rt, fields[at], "a name");
}

/// (lower upper cost type name), with a name or without.
Variable read_variable(const RuntimeBinding& rt, const LispVal value) {
    const auto f = elements(rt, value, "a variable");
    if (f.size() != 4 && f.size() != 5) {
        throw ModelError(ErrorKind::Invalid,
                         "a variable should be (lower upper cost type), and a name if it has one");
    }
    return Variable{
        .cost = number(rt, f[2], "a variable's cost"),
        .lower = limit(rt, f[0], -kInfinity, "a variable's lower bound"),
        .upper = limit(rt, f[1], kInfinity, "a variable's upper bound"),
        .type = static_cast<VarType>(named(rt, f[3], kTypes, "a variable's type")),
        .name = optional_name(rt, f, 4),
    };
}

/// A list of (variable . coefficient), or a vector with a coefficient for
/// every variable.
std::vector<std::pair<int, double>> read_entries(const RuntimeBinding& rt, const LispVal value,
                                                 const int num_variables) {
    std::vector<std::pair<int, double>> out;
    const auto items = elements(rt, value, "a row's coefficients");
    if (is_vector(rt, value)) {
        if (items.size() != static_cast<std::size_t>(num_variables)) {
            throw ModelError(ErrorKind::Invalid,
                             "a vector of coefficients should have one for each of the "
                                 + std::to_string(num_variables) + " variables, not "
                                 + std::to_string(items.size()));
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            out.emplace_back(static_cast<int>(i), number(rt, items[i], "a coefficient"));
        }
        return out;
    }
    for (const LispVal item : items) {
        const auto entry = as_pair(rt, item);
        if (!entry) {
            throw ModelError(ErrorKind::Invalid,
                             "a row's coefficients should be a list of (variable . coefficient)");
        }
        out.emplace_back(index(rt, entry->first, "a row's variable"),
                         number(rt, entry->second, "a coefficient"));
    }
    return out;
}

/// (lower upper coefficients name), with a name or without.
Row read_row(const RuntimeBinding& rt, const LispVal value, const int num_variables) {
    const auto f = elements(rt, value, "a row");
    if (f.size() != 3 && f.size() != 4) {
        throw ModelError(
            ErrorKind::Invalid,
            "a row should be (lower upper coefficients), and a name if it has one");
    }
    return Row{
        .lower = limit(rt, f[0], -kInfinity, "a row's lower limit"),
        .upper = limit(rt, f[1], kInfinity, "a row's upper limit"),
        .entries = read_entries(rt, f[2], num_variables),
        .name = optional_name(rt, f, 3),
    };
}

/// A list of (i j value), each place once for both halves; or a square matrix
/// (a vector of row vectors), which has to be symmetric.
std::vector<QuadraticEntry> read_quadratic(const RuntimeBinding& rt, const LispVal value) {
    std::vector<QuadraticEntry> out;
    const auto items = elements(rt, value, "the quadratic part");
    if (!is_vector(rt, value)) {
        for (const LispVal item : items) {
            const auto f = elements(rt, item, "an entry of the quadratic part");
            if (f.size() != 3) {
                throw ModelError(ErrorKind::Invalid,
                                 "an entry of the quadratic part should be (i j value)");
            }
            out.push_back({index(rt, f[0], "a variable of the quadratic part"),
                           index(rt, f[1], "a variable of the quadratic part"),
                           number(rt, f[2], "a value of the quadratic part")});
        }
        return out;
    }
    std::vector<std::vector<double>> rows;
    for (const LispVal item : items) {
        rows.push_back(numbers(rt, item, "a row of the quadratic part"));
        if (rows.back().size() != items.size()) {
            throw ModelError(ErrorKind::Invalid, "the quadratic part should be a square matrix");
        }
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        for (std::size_t j = 0; j <= i; ++j) {
            const double a = rows[i][j];
            const double b = rows[j][i];
            if (std::abs(a - b) > 1e-9 * (std::max)(std::abs(a), std::abs(b))) {
                throw ModelError(ErrorKind::Invalid,
                                 "the quadratic part should be a symmetric matrix");
            }
            if (a != 0.0 || b != 0.0) {
                out.push_back({static_cast<int>(i), static_cast<int>(j), (a + b) / 2.0});
            }
        }
    }
    return out;
}

bool read_maximise(const RuntimeBinding& rt, const LispVal value) {
    return named(rt, value, std::array<std::string_view, 2>{"min", "max"}, "the sense") == 1;
}

/// HiGHS writes time_limit where Eta writes time-limit. Either will do.
std::string option_name(const RuntimeBinding& rt, const LispVal value) {
    std::string name = text(rt, value, "an option's name");
    std::ranges::replace(name, '-', '_');
    return name;
}

// ---------------------------------------------------------------------------
// Primitives

LispVal version(const RuntimeBinding& rt, PrimitiveArgs) {
    return ValueBuilder(rt).string(Model::version());
}

LispVal make(const RuntimeBinding& rt, PrimitiveArgs) {
    return box(rt, std::make_unique<Model>());
}

LispVal is_model(const RuntimeBinding& rt, const PrimitiveArgs args) {
    return ValueBuilder::boolean(model_or_null(rt, args[0]) != nullptr);
}

LispVal num_vars(const RuntimeBinding& rt, const PrimitiveArgs args) {
    return ValueBuilder(rt).integer(model(rt, args[0]).num_variables());
}

LispVal num_rows(const RuntimeBinding& rt, const PrimitiveArgs args) {
    return ValueBuilder(rt).integer(model(rt, args[0]).num_rows());
}

LispVal add_vars(const RuntimeBinding& rt, const PrimitiveArgs args) {
    Model& m = model(rt, args[0]);
    std::vector<Variable> variables;
    for (const LispVal item : elements(rt, args[1], "the variables")) {
        variables.push_back(read_variable(rt, item));
    }
    return ValueBuilder(rt).integer(m.add_variables(variables));
}

LispVal add_rows(const RuntimeBinding& rt, const PrimitiveArgs args) {
    Model& m = model(rt, args[0]);
    const int n = m.num_variables();
    std::vector<Row> rows;
    for (const LispVal item : elements(rt, args[1], "the rows")) {
        rows.push_back(read_row(rt, item, n));
    }
    return ValueBuilder(rt).integer(m.add_rows(std::move(rows)));
}

LispVal delete_vars(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).delete_variables(indices(rt, args[1], "the variables"));
    return args[0];
}

LispVal delete_rows(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).delete_rows(indices(rt, args[1], "the rows"));
    return args[0];
}

LispVal set_cost(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_cost(index(rt, args[1], "a variable"), number(rt, args[2], "a cost"));
    return args[0];
}

LispVal set_bounds(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_bounds(index(rt, args[1], "a variable"),
                                  limit(rt, args[2], -kInfinity, "a lower bound"),
                                  limit(rt, args[3], kInfinity, "an upper bound"));
    return args[0];
}

LispVal set_type(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_type(index(rt, args[1], "a variable"),
                                static_cast<VarType>(named(rt, args[2], kTypes, "the type")));
    return args[0];
}

LispVal set_range(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_range(index(rt, args[1], "a row"),
                                 limit(rt, args[2], -kInfinity, "a lower limit"),
                                 limit(rt, args[3], kInfinity, "an upper limit"));
    return args[0];
}

LispVal set_coefficient(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_coefficient(index(rt, args[1], "a row"),
                                       index(rt, args[2], "a variable"),
                                       number(rt, args[3], "a coefficient"));
    return args[0];
}

LispVal set_sense(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_maximise(read_maximise(rt, args[1]));
    return args[0];
}

LispVal set_offset(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_offset(number(rt, args[1], "the offset"));
    return args[0];
}

LispVal set_quadratic(const RuntimeBinding& rt, const PrimitiveArgs args) {
    Model& m = model(rt, args[0]);
    if (is_vector(rt, args[1])
        && elements(rt, args[1], "the quadratic part").size()
            != static_cast<std::size_t>(m.num_variables())) {
        throw ModelError(ErrorKind::Invalid,
                         "the quadratic part should have a row for each of the "
                             + std::to_string(m.num_variables()) + " variables");
    }
    m.set_quadratic(read_quadratic(rt, args[1]));
    return args[0];
}

LispVal name_var(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_variable_name(index(rt, args[1], "a variable"),
                                         text(rt, args[2], "a name"));
    return args[0];
}

LispVal name_row(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_row_name(index(rt, args[1], "a row"), text(rt, args[2], "a name"));
    return args[0];
}

LispVal index_or_false(const RuntimeBinding& rt, const std::optional<int> found) {
    return found ? ValueBuilder(rt).integer(*found) : nb::False;
}

LispVal find_var(const RuntimeBinding& rt, const PrimitiveArgs args) {
    return index_or_false(rt, model(rt, args[0]).find_variable(text(rt, args[1], "a name")));
}

LispVal find_row(const RuntimeBinding& rt, const PrimitiveArgs args) {
    return index_or_false(rt, model(rt, args[0]).find_row(text(rt, args[1], "a name")));
}

LispVal set_option(const RuntimeBinding& rt, const PrimitiveArgs args) {
    Model& m = model(rt, args[0]);
    const std::string name = option_name(rt, args[1]);
    OptionValue value;
    if (args[2] == nb::True || args[2] == nb::False) {
        value = args[2] == nb::True;
    } else if (auto given = text_of(rt, args[2])) {
        value = std::move(*given);
    } else {
        value = limit(rt, args[2], 0.0, "the value of option " + name);
    }
    m.set_option(name, value);
    return args[0];
}

LispVal option(const RuntimeBinding& rt, const PrimitiveArgs args) {
    const OptionValue value = model(rt, args[0]).option(option_name(rt, args[1]));
    ValueBuilder b(rt);
    if (const auto* flag = std::get_if<bool>(&value)) return ValueBuilder::boolean(*flag);
    if (const auto* whole = std::get_if<int>(&value)) return b.integer(*whole);
    if (const auto* real = std::get_if<double>(&value)) return b.real(*real);
    return b.string(std::get<std::string>(value));
}

LispVal solve(const RuntimeBinding& rt, const PrimitiveArgs args) {
    const Solution s = model(rt, args[0]).solve();
    ValueBuilder b(rt);
    const auto reals_or_false = [&](const bool present, const std::vector<double>& values) {
        return present ? b.reals(values) : nb::False;
    };
    // The vectors are empty both when there is nothing to tell and when there
    // is nothing to tell it of, as with the duals of a model without rows.
    const bool found = s.objective.has_value();
    const bool has_duals = found && s.reduced_costs.size() == s.values.size();
    return b.hash_map({
        {"status", b.symbol(s.status)},
        {"objective", b.real_or_false(s.objective)},
        {"bound", b.real_or_false(s.bound)},
        {"gap", b.real_or_false(s.gap)},
        {"values", reals_or_false(found, s.values)},
        {"activity", reals_or_false(found, s.activity)},
        {"duals", reals_or_false(has_duals, s.duals)},
        {"reduced-costs", reals_or_false(has_duals, s.reduced_costs)},
        {"iterations", b.integer(s.iterations)},
        {"nodes", b.integer(s.nodes)},
        {"seconds", b.real(s.seconds)},
    });
}

LispVal set_start(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).set_start(numbers(rt, args[1], "the start"));
    return args[0];
}

LispVal basis(const RuntimeBinding& rt, const PrimitiveArgs args) {
    const auto found = model(rt, args[0]).basis();
    if (!found) return nb::False;
    ValueBuilder b(rt);
    const auto symbols = [&](const std::vector<int>& statuses) {
        std::vector<LispVal> out;
        for (const int status : statuses) {
            out.push_back(b.symbol(kBasis.at(static_cast<std::size_t>(status))));
        }
        return b.vector(std::move(out));
    };
    const LispVal variables = symbols(found->variables);
    return b.cons(variables, symbols(found->rows));
}

LispVal set_basis(const RuntimeBinding& rt, const PrimitiveArgs args) {
    Model& m = model(rt, args[0]);
    const auto halves = as_pair(rt, args[1]);
    if (!halves) throw ModelError(ErrorKind::Invalid, "the basis should be what highs:basis gave");
    const auto statuses = [&](const LispVal value) {
        std::vector<int> out;
        for (const LispVal item : elements(rt, value, "the basis")) {
            out.push_back(named(rt, item, kBasis, "a status in the basis"));
        }
        return out;
    };
    m.set_basis({statuses(halves->first), statuses(halves->second)});
    return args[0];
}

LispVal certificate(const RuntimeBinding& rt, const PrimitiveArgs args) {
    const auto found = model(rt, args[0]).certificate();
    if (!found) return nb::False;
    ValueBuilder b(rt);
    return b.hash_map({
        {"weights", b.reals(found->weights)},
        {"least", b.real(found->least)},
        {"most", b.real(found->most)},
    });
}

/// #(sense offset variables rows quadratic options)
LispVal problem(const RuntimeBinding& rt, const PrimitiveArgs args) {
    const Model& m = model(rt, args[0]);
    const Problem p = m.problem();
    ValueBuilder b(rt);
    const auto name = [&](const std::string& given) {
        return given.empty() ? nb::False : b.string(given);
    };
    std::vector<LispVal> variables, rows, quadratic, options;
    for (const auto& v : p.variables) {
        const LispVal named_as = name(v.name);
        variables.push_back(b.vector({b.real_or_false(v.lower), b.real_or_false(v.upper),
                                      b.real(v.cost),
                                      b.symbol(kTypes.at(static_cast<std::size_t>(v.type))),
                                      named_as}));
    }
    for (const auto& r : p.rows) {
        std::vector<LispVal> entries;
        for (const auto& [variable, value] : r.entries) {
            entries.push_back(b.cons(b.integer(variable), b.real(value)));
        }
        const LispVal coefficients = b.list(entries);
        const LispVal named_as = name(r.name);
        rows.push_back(b.vector(
            {b.real_or_false(r.lower), b.real_or_false(r.upper), coefficients, named_as}));
    }
    for (const auto& q : p.quadratic) {
        quadratic.push_back(b.list({b.integer(q.i), b.integer(q.j), b.real(q.value)}));
    }
    for (const auto& [option_name, value] : m.options()) {
        LispVal boxed = nb::False;
        if (const auto* flag = std::get_if<bool>(&value)) boxed = ValueBuilder::boolean(*flag);
        if (const auto* whole = std::get_if<int>(&value)) boxed = b.integer(*whole);
        if (const auto* real = std::get_if<double>(&value)) boxed = b.real(*real);
        if (const auto* words = std::get_if<std::string>(&value)) boxed = b.string(*words);
        std::string dashed = option_name;
        std::ranges::replace(dashed, '_', '-');
        options.push_back(b.cons(b.symbol(dashed), boxed));
    }
    const LispVal sense = b.symbol(p.maximise ? "max" : "min");
    const LispVal offset = b.real(p.offset);
    const LispVal all_variables = b.vector(std::move(variables));
    const LispVal all_rows = b.vector(std::move(rows));
    const LispVal all_quadratic = b.list(quadratic);
    const LispVal all_options = b.list(options);
    return b.vector({sense, offset, all_variables, all_rows, all_quadratic, all_options});
}

LispVal copy(const RuntimeBinding& rt, const PrimitiveArgs args) {
    const Model& from = model(rt, args[0]);
    auto made = std::make_unique<Model>();
    for (const auto& [name, value] : from.options()) made->set_option(name, value);
    made->load(from.problem());
    return box(rt, std::move(made));
}

LispVal read(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).read(text(rt, args[1], "the path"));
    return args[0];
}

LispVal write(const RuntimeBinding& rt, const PrimitiveArgs args) {
    model(rt, args[0]).write(text(rt, args[1], "the path"));
    return args[0];
}

// ---------------------------------------------------------------------------
// Registration

struct PrimitiveSpec {
    const char* name;
    std::uint32_t arity;
    LispVal (*fn)(const RuntimeBinding&, PrimitiveArgs);
};

/// Every primitive of the sidecar. eta.toml's [native] primitives must list
/// the same ones.
constexpr PrimitiveSpec kPrimitives[] = {
    {"%highs-version", 0u, &version},
    {"%highs-make", 0u, &make},
    {"%highs-model?", 1u, &is_model},
    {"%highs-num-vars", 1u, &num_vars},
    {"%highs-num-rows", 1u, &num_rows},
    {"%highs-add-vars!", 2u, &add_vars},
    {"%highs-add-rows!", 2u, &add_rows},
    {"%highs-delete-vars!", 2u, &delete_vars},
    {"%highs-delete-rows!", 2u, &delete_rows},
    {"%highs-set-cost!", 3u, &set_cost},
    {"%highs-set-bounds!", 4u, &set_bounds},
    {"%highs-set-type!", 3u, &set_type},
    {"%highs-set-range!", 4u, &set_range},
    {"%highs-set-coefficient!", 4u, &set_coefficient},
    {"%highs-set-sense!", 2u, &set_sense},
    {"%highs-set-offset!", 2u, &set_offset},
    {"%highs-set-quadratic!", 2u, &set_quadratic},
    {"%highs-name-var!", 3u, &name_var},
    {"%highs-name-row!", 3u, &name_row},
    {"%highs-find-var", 2u, &find_var},
    {"%highs-find-row", 2u, &find_row},
    {"%highs-set-option!", 3u, &set_option},
    {"%highs-option", 2u, &option},
    {"%highs-solve", 1u, &solve},
    {"%highs-set-start!", 2u, &set_start},
    {"%highs-basis", 1u, &basis},
    {"%highs-set-basis!", 2u, &set_basis},
    {"%highs-certificate", 1u, &certificate},
    {"%highs-problem", 1u, &problem},
    {"%highs-copy", 1u, &copy},
    {"%highs-read!", 2u, &read},
    {"%highs-write", 2u, &write},
};

/// Errors are tagged highs:invalid for a bad argument and highs:solver for
/// trouble in HiGHS, so that a program can catch one of them.
PrimitiveResult call(const PrimitiveSpec& spec, const RuntimeBinding& rt,
                     const PrimitiveArgs args) {
    using eta::runtime::error::make_tagged_error;
    try {
        return spec.fn(rt, args);
    } catch (const ModelError& e) {
        return std::unexpected(make_tagged_error(
            e.kind == ErrorKind::Invalid ? "highs:invalid" : "highs:solver",
            std::string("highs: ") + e.what()));
    } catch (const EtaError& e) {
        return std::unexpected(e.error);
    } catch (const std::exception& e) {
        return std::unexpected(
            make_tagged_error("highs:solver", std::string("highs: ") + e.what()));
    }
}

/// One runtime's callables, at addresses that stay valid while they are held.
using BoundPrimitives = std::unique_ptr<PrimitiveFunc[]>;

/// Keyed by runtime context, and kept only for a host that does not copy the
/// callables as they are registered (no copies_callables_on_register). A
/// later runtime at the same address replaces the entry.
std::mutex g_bound_mutex;
std::unordered_map<const void*, BoundPrimitives> g_bound;

int fail(const EtaNativeApiV1* api, const char* message) {
    if (api != nullptr && api->report_error != nullptr) {
        api->report_error(api->user_data, message);
    }
    return ETA_NATIVE_STATUS_ERROR;
}

} // namespace

int register_highs_primitives(const EtaNativeApiV1* api) {
    if (api == nullptr || api->register_primitive == nullptr) {
        return fail(api, "highs sidecar requires register_primitive callback support");
    }
    if (!ETA_NATIVE_API_V1_HAS_FIELD(api, alloc_native_object)
        || api->alloc_native_object == nullptr
        || !ETA_NATIVE_API_V1_HAS_FIELD(api, get_native_object)
        || api->get_native_object == nullptr) {
        return fail(api, "highs sidecar requires NativeObject API support");
    }
    const auto* binding =
        static_cast<const eta::native::SidecarRuntimeBindingV1*>(api->runtime_context);
    if (binding == nullptr || binding->heap == nullptr || binding->intern_table == nullptr) {
        return fail(api, "highs sidecar requires the runtime's heap and intern table");
    }
    const RuntimeBinding rt{
        .context = api->runtime_context,
        .alloc_native_object = api->alloc_native_object,
        .get_native_object = api->get_native_object,
        .heap = binding->heap,
        .intern_table = binding->intern_table,
    };

    auto bound = std::make_unique<PrimitiveFunc[]>(std::size(kPrimitives));
    for (std::size_t i = 0; i < std::size(kPrimitives); ++i) {
        const PrimitiveSpec& spec = kPrimitives[i];
        bound[i] = [rt, &spec](const PrimitiveArgs args) { return call(spec, rt, args); };
        if (api->register_primitive(api->user_data, spec.name, spec.arity, 0u, &bound[i])
            != ETA_NATIVE_STATUS_OK) {
            return ETA_NATIVE_STATUS_ERROR;
        }
    }

    const bool host_copies = ETA_NATIVE_API_V1_HAS_FIELD(api, copies_callables_on_register)
        && api->copies_callables_on_register != 0;
    if (!host_copies) {
        const std::lock_guard<std::mutex> guard(g_bound_mutex);
        g_bound.insert_or_assign(api->runtime_context, std::move(bound));
    }
    return ETA_NATIVE_STATUS_OK;
}

} // namespace eta::highs_sidecar
