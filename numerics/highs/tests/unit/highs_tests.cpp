// The model against answers worked out by hand, and the sidecar's entrypoint.
// Usage: eta_highs_unit_tests <package folder>

#include "eta/highs/highs_metadata.h"
#include "eta/highs/highs_model.h"
#include "eta/highs/highs_values.h"
#include "eta/runtime/memory/mark_sweep_gc.h"
#include "eta/runtime/types/primitive.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <limits>
#include <span>
#include <string>
#include <thread>
#include <vector>

extern "C" int eta_register_highs_extension_v1(const EtaNativeApiV1* api,
                                               EtaExtensionInfoV1* out_info);

namespace {

using namespace eta::highs_sidecar;
constexpr double kInf = std::numeric_limits<double>::infinity();

int g_failures = 0;

void expect(const bool condition, const std::string& message) {
    if (condition) return;
    std::cerr << "FAILED: " << message << '\n';
    ++g_failures;
}

bool approx(const double a, const double b, const double within = 1e-7) {
    return std::abs(a - b) <= within;
}

bool approx(const std::optional<double>& a, const double b, const double within = 1e-7) {
    return a && approx(*a, b, within);
}

template <typename Body>
void expect_error(const ErrorKind kind, const std::string& words, const std::string& message,
                  const Body& body) {
    try {
        body();
        expect(false, message + " (no error)");
    } catch (const ModelError& e) {
        expect(e.kind == kind && std::string(e.what()).find(words) != std::string::npos,
               message + " (got: " + e.what() + ")");
    }
}

Variable var(const double lower, const double upper, const double cost,
             const VarType type = VarType::Continuous) {
    return {.cost = cost, .lower = lower, .upper = upper, .type = type};
}

/// max 3x + 5y, x <= 4, 2y <= 12, 3x + 2y <= 18: x = 2, y = 6, 36.
void fill_textbook(Model& m) {
    m.set_maximise(true);
    m.add_variables({var(0, kInf, 3), var(0, kInf, 5)});
    m.add_rows({{-kInf, 4, {{0, 1.0}}}, {-kInf, 12, {{1, 2.0}}}, {-kInf, 18, {{0, 3.0}, {1, 2.0}}}});
}

void linear() {
    Model m;
    fill_textbook(m);
    const Solution s = m.solve();
    expect(s.status == "optimal" && approx(s.objective, 36), "the textbook model's objective is 36");
    expect(approx(s.values.at(0), 2) && approx(s.values.at(1), 6), "at x = 2, y = 6");
    expect(approx(s.duals.at(0), 0) && approx(s.duals.at(1), 1.5) && approx(s.duals.at(2), 1),
           "its duals are 0, 1.5 and 1");
    expect(approx(s.activity.at(2), 18) && approx(s.bound, 36) && !s.gap, "activity, bound and gap");

    // Change it and solve again.
    m.set_range(2, -kInf, 20);
    expect(approx(m.solve().objective, 38), "two more of the third row add 2 times its dual");
    m.add_rows({{-kInf, 5, {{1, 1.0}}}});
    expect(approx(m.solve().objective, 35), "a row added after a solve holds");
    m.delete_rows({3});
    m.set_cost(0, 0);
    expect(approx(m.solve().objective, 30), "a row deleted and a cost changed");
    m.set_offset(5);
    expect(approx(m.solve().objective, 35), "the offset counts");
    expect(m.basis().has_value(), "a solved linear model has a basis");
}

void repeated_entries() {
    Model m;
    m.add_variables({var(0, kInf, 1)});
    m.add_rows({{6, kInf, {{0, 1.0}, {0, 2.0}}}});
    expect(approx(m.solve().values.at(0), 2), "coefficients for the same variable add up");
}

void whole_numbers() {
    Model m;
    m.set_maximise(true);
    // A knapsack: 60/10, 100/20, 120/30 in 50. The best is the last two, 220.
    for (const double value : {60.0, 100.0, 120.0}) {
        m.add_variables({var(0, 1, value, VarType::Integer)});
    }
    m.add_rows({{-kInf, 50, {{0, 10.0}, {1, 20.0}, {2, 30.0}}}});
    const Solution s = m.solve();
    expect(s.status == "optimal" && approx(s.objective, 220, 1e-6), "the knapsack holds 220");
    expect(approx(s.gap, 0, 1e-4) && s.duals.empty(), "it has a gap and no duals");
    m.set_start({0, 1, 1});
    expect(approx(m.solve().objective, 220, 1e-6), "solved again from a start");

    Model semi;
    semi.add_variables({var(2, 10, 1, VarType::SemiContinuous)});
    expect(approx(semi.solve().values.at(0), 0), "a semi-continuous variable may be 0");
    semi.add_rows({{1, kInf, {{0, 1.0}}}});
    expect(approx(semi.solve().values.at(0), 2), "or at least its lower bound");
    expect_error(ErrorKind::Invalid, "upper bound", "a semi-continuous variable needs a bound",
                 [&] { semi.add_variables({var(2, kInf, 1, VarType::SemiContinuous)}); });
}

void quadratic() {
    Model m;
    m.add_variables({var(0, 1, 0), var(0, 1, 0)});
    m.add_rows({{1, 1, {{0, 1.0}, {1, 1.0}}}});
    // Variances 0.04 and 0.09, covariance 0.006: weight (0.09-0.006)/(0.13-0.012).
    m.set_quadratic({{0, 0, 0.04}, {1, 1, 0.09}, {1, 0, 0.006}});
    const double w = 0.084 / 0.118;
    const Solution s = m.solve();
    expect(s.status == "optimal" && approx(s.values.at(0), w, 1e-6), "the least variance weights");
    expect(approx(s.objective,
                (0.04 * w * w + 0.09 * (1 - w) * (1 - w) + 2 * 0.006 * w * (1 - w)) / 2, 1e-9),
           "the objective is half the variance");
    const auto kept = m.problem().quadratic;
    expect(kept.size() == 3, "the quadratic part reads back");

    m.set_quadratic({{0, 0, 1}, {1, 1, 1}, {0, 1, 2}});
    expect_error(ErrorKind::Invalid, "not convex", "an indefinite matrix is refused",
                 [&] { (void)m.solve(); });
    m.set_quadratic({{0, 0, 1}, {1, 1, 1}, {0, 1, 1}});
    expect(m.solve().status == "optimal", "a matrix of less than full rank is not");
    m.set_maximise(true);
    expect_error(ErrorKind::Invalid, "not concave", "a convex one has no maximum",
                 [&] { (void)m.solve(); });
    m.set_maximise(false);
    m.set_quadratic({});
    m.set_cost(0, 1);
    expect(approx(m.solve().values.at(0), 0), "the quadratic part can be taken away");

    m.set_quadratic({{0, 0, 1}});
    m.set_type(1, VarType::Integer);
    expect_error(ErrorKind::Solver, "MIQP", "HiGHS says why it cannot solve this",
                 [&] { (void)m.solve(); });

    // Variables added after the quadratic part, then one deleted before it.
    Model later;
    later.add_variables({var(-5, 5, 0), var(-5, 5, -2)});
    later.set_quadratic({{1, 1, 1}});
    later.add_variables({var(0, 5, 1)});
    expect(approx(later.solve().values.at(1), 2, 1e-6), "a variable added after the quadratic part");
    later.delete_variables({0});
    expect(approx(later.solve().values.at(0), 2, 1e-6),
           "the quadratic part follows its variable when another is deleted");
}

/// The variances of daily returns, and smaller and larger: HiGHS does not
/// finish on the small ones unless they are scaled for it.
void quadratic_of_any_size() {
    constexpr int n = 40;
    for (const double size : {1.0, 1e-4, 1e-7, 1e5}) {
        Model m;
        m.set_option("time_limit", 10);
        m.add_variables(std::vector<Variable>(n, var(0, 0.1, 0)));
        Row all{1, 1, {}};
        std::vector<QuadraticEntry> q;
        double total = 0.0;  // of 1 / own variance
        for (int i = 0; i < n; ++i) {
            all.entries.emplace_back(i, 1.0);
            const double own = 0.5 + 0.02 * i;
            total += 1.0 / own;
            for (int j = 0; j <= i; ++j) q.push_back({i, j, size * (0.3 + (i == j ? own : 0.0))});
        }
        m.add_rows({all});
        m.set_quadratic(q);
        const Solution s = m.solve();
        const std::string which = " with variances of about " + std::to_string(size);
        expect(s.status == "optimal", "a quadratic model is solved" + which);
        if (s.status != "optimal") continue;
        // Each weight goes as 1 / own variance, and the variance is 0.3 + 1/total.
        expect(approx(s.values.at(0), 1.0 / 0.5 / total, 1e-6)
                   && approx(s.values.at(n - 1), 1.0 / (0.5 + 0.02 * (n - 1)) / total, 1e-6),
               "with the right weights" + which);
        expect(approx(*s.objective / size, (0.3 + 1.0 / total) / 2, 1e-7)
                   && approx(s.duals.at(0) / size, 0.3 + 1.0 / total, 1e-6),
               "and the right objective and dual" + which);
        expect(std::get<int>(m.option("user_objective_scale")) == 0, "the option is put back");
    }
}

void no_answer() {
    Model m;
    m.add_variables({var(0, 0.6, 0), var(0, 0.3, 0)});
    m.add_rows({{1, 1, {{0, 1.0}, {1, 1.0}}}});
    Solution s = m.solve();
    expect(s.status == "infeasible" && !s.objective && s.values.empty(),
           "caps of 0.6 and 0.3 cannot add up to 1");
    const auto c = m.certificate();
    expect(c && approx(c->weights.at(0), 1) && approx(c->least, 1) && approx(c->most, 0.9),
           "the proof: at least 1, at most 0.9");
    m.set_bounds(1, 0, 0.5);
    expect(m.solve().status == "optimal" && !m.certificate(), "put right, it has no proof");

    // Two rows that clash, with limits on opposite sides and an idle third.
    Model rows;
    rows.add_variables({var(-kInf, kInf, 1), var(-kInf, kInf, 1)});
    rows.add_rows({{-kInf, 2, {{0, 1.0}, {1, 1.0}}},
                   {-10, 10, {{0, 1.0}}},
                   {7, kInf, {{0, 2.0}, {1, 2.0}}}});
    expect(rows.solve().status == "infeasible", "x + y <= 2 clashes with 2x + 2y >= 7");
    const auto proof = rows.certificate();
    expect(proof && proof->least > proof->most && approx(proof->weights.at(1), 0)
               && approx(proof->weights.at(0), -2 * proof->weights.at(2)),
           "the proof weighs the two that clash 2 to 1, and leaves the third out");

    Model whole;
    whole.add_variables({var(0, 1, 0, VarType::Integer)});
    whole.add_rows({{1, 1, {{0, 2.0}}}});
    expect(whole.solve().status == "infeasible" && !whole.certificate(),
           "2x = 1 has no whole answer, and no proof of this kind");

    Model unbounded;
    unbounded.add_variables({var(0, kInf, -1)});
    expect(unbounded.solve().status == "unbounded", "an objective without end");
    Model empty;
    expect(empty.solve().status == "empty" || empty.solve().status == "optimal",
           "a model with nothing in it can be solved");
    Model crossed;
    crossed.add_variables({var(1, 0, 0)});
    expect(crossed.solve().status == "infeasible", "bounds the wrong way round");
}

void options() {
    Model m;
    m.set_option("time_limit", 7);
    expect(std::get<double>(m.option("time_limit")) == 7.0, "a whole number will do for a real");
    m.set_option("presolve", false);
    expect(std::get<std::string>(m.option("presolve")) == "off", "#f is off");
    expect_error(ErrorKind::Invalid, "no option", "an unknown option is refused",
                 [&] { m.set_option("time_limt", 7); });
    expect_error(ErrorKind::Invalid, "threads", "so is a value of the wrong type",
                 [&] { m.set_option("threads", 1.5); });
    expect_error(ErrorKind::Invalid, "presolve", "and a value it will not take",
                 [&] { m.set_option("presolve", std::string("perhaps")); });
    expect_error(ErrorKind::Invalid, "no variable 3", "a variable that is not there",
                 [&] { m.set_cost(3, 1); });
    expect_error(ErrorKind::Invalid, "no row 0", "a row that is not there",
                 [&] { m.set_range(0, 0, 1); });
}

void threads() {
    // One model with four threads and one with one, in turn, on several threads.
    const auto body = [] {
        Model one, four;
        fill_textbook(one);
        fill_textbook(four);
        four.set_option("threads", 4);
        bool good = true;
        for (int i = 0; i < 5; ++i) {
            good = good && approx(four.solve().objective, 36) && approx(one.solve().objective, 36);
        }
        return good;
    };
    bool good[3] = {false, false, false};
    {
        std::vector<std::jthread> running;
        for (bool& g : good) running.emplace_back([&g, &body] { g = body(); });
    }
    expect(good[0] && good[1] && good[2], "solves on several threads, with several threads");
}

/// HiGHS adds the time of every solve to one total and stops when that passes
/// the limit. The model starts the clock again for each.
void time_limit_is_for_each_solve() {
    Model m;
    fill_textbook(m);
    double total = 0.0;
    double longest = 0.0;
    for (int i = 0; i < 50; ++i) {
        m.set_cost(0, 3.0 + (i % 2));
        const double seconds = m.solve().seconds;
        total += seconds;
        longest = (std::max)(longest, seconds);
    }
    m.set_cost(0, 3);
    const double last = m.solve().seconds;
    expect(last < total || total == 0.0, "the time is that of one solve");
    m.set_option("time_limit", (std::max)(0.5, 5 * longest));
    expect(m.solve().status == "optimal", "time taken before does not count");
}

void whole_problem(const std::string& scratch) {
    Model m;
    fill_textbook(m);
    m.set_type(0, VarType::Integer);
    m.set_variable_name(0, "doors");
    m.set_row_name(2, "plant3");
    m.set_option("time_limit", 9.0);
    const Problem p = m.problem();
    expect(p.maximise && p.variables.size() == 2 && p.rows.size() == 3
               && p.variables[0].name == "doors" && p.variables[0].type == VarType::Integer
               && p.rows[2].name == "plant3" && p.rows[2].entries.size() == 2
               && p.rows[0].lower == -kInf && p.rows[0].upper == 4,
           "the problem reads back");
    Model again;
    again.load(p);
    expect(approx(again.solve().objective, 36, 1e-6), "and solves the same when loaded");
    again.load(p);
    expect(again.num_variables() == 2 && again.find_variable("doors") == 0
               && again.find_row("plant3") == 2 && !again.find_row("plant4"),
           "loading replaces what was there, names included");

    for (const std::string extension : {".lp", ".mps"}) {
        const std::string path = scratch + "/eta_highs_test" + extension;
        m.write(path);
        Model file;
        file.read(path);
        expect(approx(file.solve().objective, 36, 1e-6) && file.find_variable("doors").has_value(),
               "a model survives a " + extension + " file");
        std::filesystem::remove(path);
    }
    expect_error(ErrorKind::Solver, "cannot read", "a missing file is an error",
                 [&] { again.read(scratch + "/no-such-file.mps"); });
}

// ---------------------------------------------------------------------------
// The sidecar in a runtime

using eta::runtime::types::PrimitiveFunc;
namespace nb = eta::runtime::nanbox;

struct Registered {
    std::string name;  ///< As eta.toml writes it: "%name/arity".
    PrimitiveFunc func;
};

/// A runtime with a collector whose only roots are the external ones, run
/// before every allocation of a vector, pair or map in effect: a value that
/// C++ forgot to root does not survive.
struct Host {
    eta::runtime::memory::heap::Heap heap{1ull << 18};
    eta::runtime::memory::intern::InternTable intern_table;
    eta::runtime::memory::gc::MarkSweepGC gc;
    eta::native::SidecarRuntimeBindingV1 binding{};
    std::vector<Registered> primitives;
    std::vector<std::string> errors;
    Model* model{nullptr};  ///< The one model this host can hold.
    const EtaNativeObjectVTable* vtable{nullptr};

    Host() {
        binding.heap = &heap;
        binding.intern_table = &intern_table;
        heap.set_gc_callback([this] {
            ++collections;
            gc.collect(heap, std::span<const nb::LispVal>(heap.external_roots()));
        });
    }
    ~Host() {
        heap.set_gc_callback({});
        if (model != nullptr) vtable->destroy(model);
    }
    int collections{0};

    [[nodiscard]] EtaNativeApiV1 api() {
        EtaNativeApiV1 out{};
        out.struct_size = sizeof(EtaNativeApiV1);
        out.abi_id = ETA_NATIVE_ABI_ID_V1;
        out.user_data = this;
        out.runtime_context = &binding;
        out.copies_callables_on_register = 1;
        out.register_primitive = [](void* self, const char* name, const std::uint32_t arity,
                                    const std::uint8_t, void* callable) {
            static_cast<Host*>(self)->primitives.push_back(
                {std::string(name) + "/" + std::to_string(arity),
                 *static_cast<PrimitiveFunc*>(callable)});
            return int{ETA_NATIVE_STATUS_OK};
        };
        out.report_error = [](void* self, const char* message) {
            static_cast<Host*>(self)->errors.emplace_back(message);
        };
        out.alloc_native_object = [](void*, const EtaNativeObjectVTable* table, void* data,
                                     std::uint64_t* value) {
            g_host->vtable = table;
            g_host->model = static_cast<Model*>(data);
            *value = nb::True;  // stands for the one model
            return int{ETA_NATIVE_STATUS_OK};
        };
        out.get_native_object = [](void*, const std::uint64_t value,
                                   const EtaNativeObjectVTable*) -> void* {
            return value == nb::True ? g_host->model : nullptr;
        };
        g_host = this;
        return out;
    }
    static inline Host* g_host = nullptr;
};

std::vector<std::string> declared_primitives(const std::string& manifest) {
    std::vector<std::string> names;
    const auto start = manifest.find("\nprimitives = [");
    if (start == std::string::npos) return names;
    const auto end = manifest.find("\n]", start);
    auto at = manifest.find('"', start);
    while (at < end) {
        const auto close = manifest.find('"', at + 1);
        names.push_back(manifest.substr(at + 1, close - at - 1));
        at = manifest.find('"', close + 1);
    }
    return names;
}

void sidecar(const std::string& package_root) {
    std::ifstream file(package_root + "/eta.toml");
    const std::string manifest{std::istreambuf_iterator<char>(file), {}};
    expect(!manifest.empty(), "eta.toml can be read");

    Host host;
    const EtaNativeApiV1 api = host.api();
    EtaExtensionInfoV1 info{};
    expect(eta_register_highs_extension_v1(&api, &info) == ETA_NATIVE_STATUS_OK,
           "the entrypoint registers");
    const auto has_line = [&](const std::string& line) {
        return manifest.find("\n" + line + "\n") != std::string::npos;
    };
    expect(has_line("id = \"" + std::string(info.extension_id) + "\""), "the id is eta.toml's");
    expect(has_line("version = \"" + std::string(info.extension_version) + "\""),
           "the version is eta.toml's");
    expect(has_line("abi = \"" + std::string(info.abi_id) + "\""), "the abi is eta.toml's");

    std::vector<std::string> registered;
    for (const auto& p : host.primitives) registered.push_back(p.name);
    auto declared = declared_primitives(manifest);
    std::ranges::sort(registered);
    std::ranges::sort(declared);
    expect(!declared.empty() && registered == declared,
           "eta.toml declares exactly the primitives the sidecar registers");

    EtaNativeApiV1 without_runtime = host.api();
    without_runtime.runtime_context = nullptr;
    expect(eta_register_highs_extension_v1(&without_runtime, &info) == ETA_NATIVE_STATUS_ERROR
               && host.errors.size() == 1,
           "without a runtime it reports an error");

    // Read a big problem and its solution back on a small heap.
    const auto find = [&](const std::string& name) {
        return std::ranges::find(host.primitives, name, &Registered::name)->func;
    };
    expect(find("%highs-make/0")({}).has_value(), "a model can be made");
    std::vector<Variable> variables(400, var(0, 1, 1));
    std::vector<Row> rows;
    for (int r = 0; r < 100; ++r) {
        Row row{1, kInf, {}, "row" + std::to_string(r)};
        for (int v = 0; v < 20; ++v) row.entries.emplace_back((r * 7 + v * 13) % 400, 1.0);
        rows.push_back(std::move(row));
    }
    host.model->add_variables(variables);
    host.model->add_rows(rows);
    const nb::LispVal model = nb::True;
    for (int i = 0; i < 20; ++i) {
        for (const char* name : {"%highs-problem/1", "%highs-solve/1", "%highs-basis/1"}) {
            expect(find(name)({model}).has_value(), std::string(name) + " builds its result");
        }
    }
    expect(host.collections > 0, "collections ran while results were being built");
    const auto solved = find("%highs-solve/1")({nb::False});
    expect(!solved.has_value(), "something that is not a model is refused");
}

} // namespace

int main(const int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: eta_highs_unit_tests <package folder>\n";
        return 2;
    }
    try {
        linear();
        repeated_entries();
        whole_numbers();
        quadratic();
        quadratic_of_any_size();
        no_answer();
        options();
        threads();
        time_limit_is_for_each_solve();
        whole_problem(std::filesystem::temp_directory_path().string());
        sidecar(argv[1]);
    } catch (const std::exception& e) {
        expect(false, std::string("unexpected error: ") + e.what());
    }
    return g_failures == 0 ? 0 : 1;
}
