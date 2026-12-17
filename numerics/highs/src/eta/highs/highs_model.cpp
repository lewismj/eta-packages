#include "eta/highs/highs_model.h"

#include "interfaces/highs_c_api.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <string_view>

namespace eta::highs_sidecar {

namespace {

constexpr double kInfinity = std::numeric_limits<double>::infinity();

/// Above this many variables the quadratic part is not checked for convexity:
/// the check takes a dense matrix, and time that grows with the cube.
constexpr std::size_t kMostCheckedForConvexity = 3000;

[[noreturn]] void invalid(const std::string& message) {
    throw ModelError(ErrorKind::Invalid, message);
}

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.remove_suffix(1);
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    return text;
}

/// Keeps the last error HiGHS logs, in the string `user_data` points at.
void on_callback(const int type, const char* message, const HighsCallbackDataOut* out,
                 HighsCallbackDataIn*, void* user_data) {
    constexpr int kLogTypeError = 5;  // HighsLogType::kError
    if (type != kHighsCallbackLogging || message == nullptr || out == nullptr
        || out->log_type != kLogTypeError) {
        return;
    }
    std::string_view text = message;
    if (text.starts_with("ERROR:")) text.remove_prefix(6);
    static_cast<std::string*>(user_data)->assign(trimmed(text));
}

/// HiGHS keeps a set of threads for each calling thread, and refuses a solve
/// that asks for another number of them: so stop them when the number changes.
/// Leave none idle after a solve either, since Eta may call from another
/// thread next time.
class SolveThreads {
public:
    explicit SolveThreads(const void* highs) {
        HighsInt wanted = 1;
        Highs_getIntOptionValue(highs, "threads", &wanted);
        one_ = wanted == 1;
        if (Highs_getThreadSchedulerNumThreads() != wanted) Highs_resetThreadScheduler(1);
    }
    ~SolveThreads() {
        if (!one_) Highs_resetThreadScheduler(1);
    }
    SolveThreads(const SolveThreads&) = delete;
    SolveThreads& operator=(const SolveThreads&) = delete;

private:
    bool one_{true};
};

/// No logging while it lives: for questions whose answer may be no, which
/// HiGHS would log as errors.
class Quiet {
public:
    explicit Quiet(void* highs) : highs_(highs) {
        Highs_getBoolOptionValue(highs_, "output_flag", &before_);
        Highs_setBoolOptionValue(highs_, "output_flag", 0);
    }
    ~Quiet() { Highs_setBoolOptionValue(highs_, "output_flag", before_); }
    Quiet(const Quiet&) = delete;
    Quiet& operator=(const Quiet&) = delete;

private:
    void* highs_;
    HighsInt before_{1};
};

const char* status_name(const HighsInt status) {
    if (status == kHighsModelStatusModelEmpty) return "empty";
    if (status == kHighsModelStatusOptimal) return "optimal";
    if (status == kHighsModelStatusInfeasible) return "infeasible";
    if (status == kHighsModelStatusUnboundedOrInfeasible) return "unbounded-or-infeasible";
    if (status == kHighsModelStatusUnbounded) return "unbounded";
    if (status == kHighsModelStatusObjectiveBound) return "objective-bound";
    if (status == kHighsModelStatusObjectiveTarget) return "objective-target";
    if (status == kHighsModelStatusTimeLimit) return "time-limit";
    if (status == kHighsModelStatusIterationLimit) return "iteration-limit";
    if (status == kHighsModelStatusSolutionLimit) return "solution-limit";
    if (status == kHighsModelStatusMemoryLimit) return "memory-limit";
    if (status == kHighsModelStatusInterrupt || status == kHighsModelStatusHighsInterrupt) {
        return "interrupt";
    }
    return "unknown";
}

/// Entries sorted by index, with those that share one added together: HiGHS
/// refuses a row that names a variable twice.
void merge(std::vector<std::pair<int, double>>& entries) {
    std::ranges::stable_sort(entries, {}, &std::pair<int, double>::first);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (kept > 0 && entries[kept - 1].first == entries[i].first) {
            entries[kept - 1].second += entries[i].second;
        } else {
            entries[kept++] = entries[i];
        }
    }
    entries.resize(kept);
}

void sort_unique(std::vector<int>& indices) {
    std::ranges::sort(indices);
    const auto tail = std::ranges::unique(indices);
    indices.erase(tail.begin(), tail.end());
}

/// Is sign * Q positive semidefinite? By Cholesky, with a little added to the
/// diagonal so that a matrix of less than full rank (a factor model) passes
/// in spite of rounding.
bool is_convex(const std::vector<QuadraticEntry>& entries, const double sign) {
    std::map<int, std::size_t> place;
    for (const auto& e : entries) {
        place.try_emplace(e.i, 0);
        place.try_emplace(e.j, 0);
    }
    if (place.size() > kMostCheckedForConvexity) return true;
    std::size_t n = 0;
    for (auto& [variable, at] : place) at = n++;

    std::vector<double> a(n * n, 0.0);
    double largest = 0.0;
    for (const auto& e : entries) {
        const auto i = place[e.i];
        const auto j = place[e.j];
        a[std::max(i, j) * n + std::min(i, j)] = sign * e.value;
        largest = std::max(largest, std::abs(e.value));
    }
    const double lift = 1e-9 * largest;
    for (std::size_t j = 0; j < n; ++j) {
        double d = a[j * n + j] + lift;
        for (std::size_t k = 0; k < j; ++k) d -= a[j * n + k] * a[j * n + k];
        if (!(d > 0.0)) return false;
        const double root = std::sqrt(d);
        a[j * n + j] = root;
        for (std::size_t i = j + 1; i < n; ++i) {
            double s = a[i * n + j];
            for (std::size_t k = 0; k < j; ++k) s -= a[i * n + k] * a[j * n + k];
            a[i * n + j] = s / root;
        }
    }
    return true;
}

std::optional<double> finite(const double value) {
    return std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
}

} // namespace

const char* Model::version() { return Highs_version(); }

Model::Model() : highs_(Highs_create()) {
    if (highs_ == nullptr) throw ModelError(ErrorKind::Solver, "HiGHS could not be started");
    // Logging is on, but goes only to the callback, which keeps the last
    // error: otherwise HiGHS says no more than that something failed.
    Highs_setBoolOptionValue(highs_, "log_to_console", 0);
    Highs_setCallback(highs_, &on_callback, &last_error_);
    Highs_startCallback(highs_, kHighsCallbackLogging);
    // One thread, so that a solve gives the same answer every time, and
    // programs that solve in several actors do not fight over the processor.
    Highs_setIntOptionValue(highs_, "threads", 1);
}

Model::~Model() { Highs_destroy(highs_); }

void Model::check(const int status, const std::string& what) const {
    const std::string reason = std::exchange(last_error_, {});
    if (status != kHighsStatusError) return;
    throw ModelError(ErrorKind::Solver, reason.empty() ? what : what + ": " + reason);
}

void Model::need_variable(const int variable) const {
    if (variable < 0 || variable >= num_variables()) {
        invalid("there is no variable " + std::to_string(variable) + " (the model has "
                + std::to_string(num_variables()) + ", numbered from 0)");
    }
}

void Model::need_row(const int row) const {
    if (row < 0 || row >= num_rows()) {
        invalid("there is no row " + std::to_string(row) + " (the model has "
                + std::to_string(num_rows()) + ", numbered from 0)");
    }
}

int Model::num_variables() const { return Highs_getNumCol(highs_); }
int Model::num_rows() const { return Highs_getNumRow(highs_); }

bool Model::has_whole_numbers() const {
    const Quiet quiet(highs_);
    const int n = num_variables();
    for (int i = 0; i < n; ++i) {
        HighsInt type = kHighsVarTypeContinuous;
        // An error means that the model has no types at all.
        if (Highs_getColIntegrality(highs_, i, &type) != kHighsStatusOk) break;
        if (type != kHighsVarTypeContinuous) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Building

int Model::add_variables(const std::vector<Variable>& variables) {
    const int first = num_variables();
    if (variables.empty()) return first;
    std::vector<double> cost, lower, upper;
    std::vector<HighsInt> types;
    bool any_typed = false;
    for (const auto& v : variables) {
        cost.push_back(v.cost);
        lower.push_back(v.lower);
        upper.push_back(v.upper);
        types.push_back(static_cast<HighsInt>(v.type));
        any_typed = any_typed || v.type != VarType::Continuous;
        if ((v.type == VarType::SemiContinuous || v.type == VarType::SemiInteger)
            && (v.upper == kInfinity || v.lower < 0.0)) {
            invalid("a semi-continuous variable needs an upper bound, and a lower bound of 0 "
                    "or more");
        }
    }
    const auto count = static_cast<HighsInt>(variables.size());
    const std::vector<HighsInt> starts(variables.size(), 0);
    check(Highs_addCols(highs_, count, cost.data(), lower.data(), upper.data(), 0, starts.data(),
                        nullptr, nullptr),
          "the variables could not be added");
    if (any_typed) {
        check(Highs_changeColsIntegralityByRange(highs_, first, first + count - 1, types.data()),
              "the variables' types could not be set");
    }
    for (std::size_t i = 0; i < variables.size(); ++i) {
        if (!variables[i].name.empty()) {
            set_variable_name(first + static_cast<int>(i), variables[i].name);
        }
    }
    return first;
}

int Model::add_rows(std::vector<Row> rows) {
    const int first = num_rows();
    if (rows.empty()) return first;
    std::vector<double> lower, upper, values;
    std::vector<HighsInt> starts, index;
    for (auto& row : rows) {
        merge(row.entries);
        lower.push_back(row.lower);
        upper.push_back(row.upper);
        starts.push_back(static_cast<HighsInt>(index.size()));
        for (const auto& [variable, value] : row.entries) {
            need_variable(variable);
            if (value == 0.0) continue;
            index.push_back(variable);
            values.push_back(value);
        }
    }
    check(Highs_addRows(highs_, static_cast<HighsInt>(rows.size()), lower.data(), upper.data(),
                        static_cast<HighsInt>(index.size()), starts.data(), index.data(),
                        values.data()),
          "the rows could not be added");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!rows[i].name.empty()) set_row_name(first + static_cast<int>(i), rows[i].name);
    }
    return first;
}

void Model::delete_variables(std::vector<int> indices) {
    for (const int i : indices) need_variable(i);
    if (indices.empty()) return;
    sort_unique(indices);
    // Take the quadratic part out, and put back what is left of it under the
    // new numbers.
    auto quadratic = problem().quadratic;
    if (!quadratic.empty()) set_quadratic({});
    check(Highs_deleteColsBySet(highs_, static_cast<HighsInt>(indices.size()), indices.data()),
          "the variables could not be deleted");
    if (quadratic.empty()) return;
    std::erase_if(quadratic, [&](const QuadraticEntry& e) {
        return std::ranges::binary_search(indices, e.i) || std::ranges::binary_search(indices, e.j);
    });
    const auto renumbered = [&](const int i) {
        return i - static_cast<int>(std::ranges::lower_bound(indices, i) - indices.begin());
    };
    for (auto& e : quadratic) {
        e.i = renumbered(e.i);
        e.j = renumbered(e.j);
    }
    set_quadratic(quadratic);
}

void Model::delete_rows(std::vector<int> indices) {
    for (const int i : indices) need_row(i);
    if (indices.empty()) return;
    sort_unique(indices);
    check(Highs_deleteRowsBySet(highs_, static_cast<HighsInt>(indices.size()), indices.data()),
          "the rows could not be deleted");
}

void Model::set_cost(const int variable, const double cost) {
    need_variable(variable);
    check(Highs_changeColCost(highs_, variable, cost), "the cost could not be set");
}

void Model::set_bounds(const int variable, const double lower, const double upper) {
    need_variable(variable);
    check(Highs_changeColBounds(highs_, variable, lower, upper), "the bounds could not be set");
}

void Model::set_type(const int variable, const VarType type) {
    need_variable(variable);
    check(Highs_changeColIntegrality(highs_, variable, static_cast<HighsInt>(type)),
          "the variable's type could not be set");
}

void Model::set_range(const int row, const double lower, const double upper) {
    need_row(row);
    check(Highs_changeRowBounds(highs_, row, lower, upper), "the row's limits could not be set");
}

void Model::set_coefficient(const int row, const int variable, const double value) {
    need_row(row);
    need_variable(variable);
    check(Highs_changeCoeff(highs_, row, variable, value), "the coefficient could not be set");
}

void Model::set_maximise(const bool maximise) {
    check(Highs_changeObjectiveSense(
              highs_, maximise ? kHighsObjSenseMaximize : kHighsObjSenseMinimize),
          "the objective's sense could not be set");
    convexity_known_ = Highs_getHessianNumNz(highs_) == 0;
}

void Model::set_offset(const double offset) {
    check(Highs_changeObjectiveOffset(highs_, offset), "the offset could not be set");
}

void Model::set_quadratic(const std::vector<QuadraticEntry>& entries) {
    const int n = num_variables();
    // By column, lower triangle only, each place once.
    std::vector<std::vector<std::pair<int, double>>> columns(static_cast<std::size_t>(n));
    for (const auto& e : entries) {
        need_variable(e.i);
        need_variable(e.j);
        columns[static_cast<std::size_t>(std::min(e.i, e.j))].emplace_back(std::max(e.i, e.j),
                                                                         e.value);
    }
    std::vector<HighsInt> starts, index;
    std::vector<double> values;
    for (auto& column : columns) {
        starts.push_back(static_cast<HighsInt>(index.size()));
        merge(column);
        for (const auto& [row, value] : column) {
            if (value == 0.0) continue;
            index.push_back(row);
            values.push_back(value);
        }
    }
    // A dimension of 0 removes the quadratic part.
    check(Highs_passHessian(highs_, index.empty() ? 0 : n, static_cast<HighsInt>(index.size()),
                            kHighsHessianFormatTriangular, starts.data(), index.data(),
                            values.data()),
          "the quadratic part could not be set");
    convexity_known_ = index.empty();
}

/// HiGHS looks at the diagonal only, and gives a wrong answer for a quadratic
/// part that is not convex in some other way.
void Model::need_convex() {
    if (convexity_known_) return;
    const Problem p = problem();
    if (!is_convex(p.quadratic, p.maximise ? -1.0 : 1.0)) {
        invalid(p.maximise ? "the quadratic part is not concave, so there is no telling its maximum"
                           : "the quadratic part is not convex, so there is no telling its minimum");
    }
    convexity_known_ = true;
}

// ---------------------------------------------------------------------------
// Names

void Model::set_variable_name(const int variable, const std::string& name) {
    need_variable(variable);
    check(Highs_passColName(highs_, variable, name.c_str()), "the name could not be set");
}

void Model::set_row_name(const int row, const std::string& name) {
    need_row(row);
    check(Highs_passRowName(highs_, row, name.c_str()), "the name could not be set");
}

std::optional<int> Model::find_variable(const std::string& name) const {
    const Quiet quiet(highs_);
    HighsInt index = -1;
    const auto status = Highs_getColByName(highs_, name.c_str(), &index);
    return status == kHighsStatusOk && index >= 0 ? std::optional<int>(index) : std::nullopt;
}

std::optional<int> Model::find_row(const std::string& name) const {
    const Quiet quiet(highs_);
    HighsInt index = -1;
    const auto status = Highs_getRowByName(highs_, name.c_str(), &index);
    return status == kHighsStatusOk && index >= 0 ? std::optional<int>(index) : std::nullopt;
}

// ---------------------------------------------------------------------------
// Options

void Model::set_option(const std::string& name, const OptionValue& value) {
    HighsInt type = -1;
    if (Highs_getOptionType(highs_, name.c_str(), &type) == kHighsStatusError) {
        last_error_.clear();
        invalid("HiGHS has no option " + name);
    }
    std::optional<double> number;
    if (const auto* whole = std::get_if<int>(&value)) number = *whole;
    if (const auto* real = std::get_if<double>(&value)) number = *real;

    OptionValue stored;
    int status = kHighsStatusOk;
    if (type == kHighsOptionTypeBool) {
        const auto* flag = std::get_if<bool>(&value);
        if (flag == nullptr) invalid("option " + name + " is #t or #f");
        stored = *flag;
        status = Highs_setBoolOptionValue(highs_, name.c_str(), *flag ? 1 : 0);
    } else if (type == kHighsOptionTypeInt) {
        if (!number || *number != std::floor(*number)
            || std::abs(*number) > (std::numeric_limits<HighsInt>::max)()) {
            invalid("option " + name + " is a whole number");
        }
        stored = static_cast<int>(*number);
        status = Highs_setIntOptionValue(highs_, name.c_str(), static_cast<HighsInt>(*number));
    } else if (type == kHighsOptionTypeDouble) {
        if (!number) invalid("option " + name + " is a number");
        stored = *number;
        status = Highs_setDoubleOptionValue(highs_, name.c_str(), *number);
    } else {
        std::string text;
        if (const auto* flag = std::get_if<bool>(&value)) {
            text = *flag ? "on" : "off";  // how HiGHS spells most of these
        } else if (const auto* given = std::get_if<std::string>(&value)) {
            text = *given;
        } else {
            invalid("option " + name + " is a symbol or a string");
        }
        status = Highs_setStringOptionValue(highs_, name.c_str(), text.c_str());
        stored = std::move(text);
    }
    const std::string reason = std::exchange(last_error_, {});
    if (status == kHighsStatusError) {
        invalid(reason.empty() ? "option " + name + " does not take that value" : reason);
    }
    std::erase_if(options_, [&](const auto& option) { return option.first == name; });
    options_.emplace_back(name, std::move(stored));
}

OptionValue Model::option(const std::string& name) const {
    HighsInt type = -1;
    if (Highs_getOptionType(highs_, name.c_str(), &type) == kHighsStatusError) {
        last_error_.clear();
        invalid("HiGHS has no option " + name);
    }
    if (type == kHighsOptionTypeBool) {
        HighsInt value = 0;
        Highs_getBoolOptionValue(highs_, name.c_str(), &value);
        return value != 0;
    }
    if (type == kHighsOptionTypeInt) {
        HighsInt value = 0;
        Highs_getIntOptionValue(highs_, name.c_str(), &value);
        return static_cast<int>(value);
    }
    if (type == kHighsOptionTypeDouble) {
        double value = 0.0;
        Highs_getDoubleOptionValue(highs_, name.c_str(), &value);
        return value;
    }
    std::array<char, 4096> text{};
    Highs_getStringOptionValue(highs_, name.c_str(), text.data());
    return std::string(text.data());
}

// ---------------------------------------------------------------------------
// Solving

/// The power of two that brings the quadratic part to about 1. HiGHS's
/// quadratic solver has fixed tolerances, and does not finish when it is given
/// the covariance of daily returns, whose entries are about 0.0001.
int Model::objective_scale() const {
    const bool chosen = std::ranges::any_of(
        options_, [](const auto& option) { return option.first == "user_objective_scale"; });
    if (chosen || Highs_getHessianNumNz(highs_) == 0) return 0;
    double largest = 0.0;
    for (const auto& e : problem().quadratic) largest = (std::max)(largest, std::abs(e.value));
    return largest > 0.0 ? static_cast<int>(-std::lround(std::log2(largest))) : 0;
}

Solution Model::solve() {
    need_convex();
    last_error_.clear();
    int run_status = kHighsStatusOk;
    const int scale = objective_scale();
    if (scale != 0) Highs_setIntOptionValue(highs_, "user_objective_scale", scale);
    {
        const SolveThreads threads(highs_);
        // HiGHS counts time over every solve of a model, and would stop a later
        // one early for the time taken by those before it.
        Highs_zeroAllClocks(highs_);
        run_status = Highs_run(highs_);
    }
    if (scale != 0) Highs_setIntOptionValue(highs_, "user_objective_scale", 0);
    check(run_status, "HiGHS could not solve the model");

    Solution out;
    const HighsInt status = Highs_getModelStatus(highs_);
    out.status = status_name(status);
    out.seconds = Highs_getRunTime(highs_);

    const auto info = [&](const char* name) {
        HighsInt value = 0;
        Highs_getIntInfoValue(highs_, name, &value);
        return value;
    };
    for (const char* name : {"simplex_iteration_count", "ipm_iteration_count",
                             "pdlp_iteration_count", "qp_iteration_count"}) {
        out.iterations += (std::max)(HighsInt{0}, info(name));
    }
    std::int64_t nodes = 0;
    Highs_getInt64InfoValue(highs_, "mip_node_count", &nodes);
    out.nodes = (std::max)(std::int64_t{0}, nodes);

    const bool whole = has_whole_numbers();
    const bool has_values = info("primal_solution_status") == kHighsSolutionStatusFeasible;
    const bool has_duals = !whole && info("dual_solution_status") == kHighsSolutionStatusFeasible;
    if (has_values) {
        out.values.resize(static_cast<std::size_t>(num_variables()));
        out.activity.resize(static_cast<std::size_t>(num_rows()));
        std::vector<double> reduced(out.values.size()), duals(out.activity.size());
        Highs_getSolution(highs_, out.values.data(), reduced.data(), out.activity.data(),
                          duals.data());
        out.objective = finite(Highs_getObjectiveValue(highs_));
        if (has_duals) {
            out.reduced_costs = std::move(reduced);
            out.duals = std::move(duals);
        }
    }
    if (whole) {
        double value = 0.0;
        if (Highs_getDoubleInfoValue(highs_, "mip_dual_bound", &value) == kHighsStatusOk) {
            out.bound = finite(value);
        }
        if (has_values && Highs_getDoubleInfoValue(highs_, "mip_gap", &value) == kHighsStatusOk) {
            out.gap = finite(value);
        }
    } else if (status == kHighsModelStatusOptimal) {
        out.bound = out.objective;
    }
    last_error_.clear();
    return out;
}

void Model::set_start(const std::vector<double>& values) {
    if (values.size() != static_cast<std::size_t>(num_variables())) {
        invalid("a start needs a value for each of the " + std::to_string(num_variables())
                + " variables, not " + std::to_string(values.size()));
    }
    check(Highs_setSolution(highs_, values.data(), nullptr, nullptr, nullptr),
          "the start could not be set");
}

std::optional<Basis> Model::basis() const {
    HighsInt validity = kHighsBasisValidityInvalid;
    Highs_getIntInfoValue(highs_, "basis_validity", &validity);
    last_error_.clear();
    if (validity != kHighsBasisValidityValid) return std::nullopt;
    Basis out;
    out.variables.resize(static_cast<std::size_t>(num_variables()));
    out.rows.resize(static_cast<std::size_t>(num_rows()));
    const auto status = Highs_getBasis(highs_, out.variables.data(), out.rows.data());
    last_error_.clear();
    return status == kHighsStatusError ? std::nullopt : std::optional<Basis>(std::move(out));
}

void Model::set_basis(const Basis& basis) {
    if (basis.variables.size() != static_cast<std::size_t>(num_variables())
        || basis.rows.size() != static_cast<std::size_t>(num_rows())) {
        invalid("a basis needs a status for each of the model's variables and rows");
    }
    check(Highs_setBasis(highs_, basis.variables.data(), basis.rows.data()),
          "the basis could not be set");
}

std::optional<Certificate> Model::certificate() {
    const HighsInt status = Highs_getModelStatus(highs_);
    if (status != kHighsModelStatusInfeasible
        && status != kHighsModelStatusUnboundedOrInfeasible) {
        return std::nullopt;
    }
    const Problem p = problem();
    if (p.rows.empty()) return std::nullopt;
    std::vector<double> ray(p.rows.size(), 0.0);
    HighsInt has_ray = 0;
    {
        const SolveThreads threads(highs_);
        Highs_zeroAllClocks(highs_);
        if (Highs_getDualRay(highs_, &has_ray, ray.data()) == kHighsStatusError) has_ray = 0;
    }
    last_error_.clear();
    if (has_ray == 0) return std::nullopt;

    double largest = 0.0;
    for (const double w : ray) largest = (std::max)(largest, std::abs(w));
    if (!(largest > 0.0) || !std::isfinite(largest)) return std::nullopt;

    // Do the sum here, rather than take HiGHS's word for it.
    const auto add_up = [&](const double sign) -> std::optional<Certificate> {
        Certificate c;
        c.weights.assign(p.rows.size(), 0.0);
        std::vector<double> combined(p.variables.size(), 0.0);
        std::vector<double> scale(p.variables.size(), 0.0);
        for (std::size_t r = 0; r < p.rows.size(); ++r) {
            const double w = sign * ray[r] / largest;
            if (std::abs(w) < 1e-9) continue;
            const double limit = w > 0.0 ? p.rows[r].lower : p.rows[r].upper;
            if (!std::isfinite(limit)) return std::nullopt;
            c.weights[r] = w;
            c.least += w * limit;
            for (const auto& [variable, value] : p.rows[r].entries) {
                const auto v = static_cast<std::size_t>(variable);
                combined[v] += w * value;
                scale[v] += std::abs(w * value);
            }
        }
        double size = std::abs(c.least);
        for (std::size_t v = 0; v < combined.size(); ++v) {
            // What cancels to within rounding is nothing.
            if (std::abs(combined[v]) <= 1e-11 * scale[v]) continue;
            const double bound = combined[v] > 0.0 ? p.variables[v].upper : p.variables[v].lower;
            if (!std::isfinite(bound)) return std::nullopt;
            c.most += combined[v] * bound;
            size += std::abs(combined[v] * bound);
        }
        if (!(c.least - c.most > 1e-9 * size)) return std::nullopt;
        return c;
    };
    if (auto c = add_up(1.0)) return c;
    return add_up(-1.0);
}

// ---------------------------------------------------------------------------
// The whole problem

Problem Model::problem() const {
    const Quiet quiet(highs_);  // asking for a name that is not there logs an error
    const auto n = static_cast<std::size_t>(num_variables());
    const auto m = static_cast<std::size_t>(num_rows());
    const auto nz = static_cast<std::size_t>(Highs_getNumNz(highs_));
    const auto qnz = static_cast<std::size_t>(Highs_getHessianNumNz(highs_));
    std::vector<double> cost(n), lower(n), upper(n), row_lower(m), row_upper(m), a_value(nz),
        q_value(qnz);
    std::vector<HighsInt> a_start(m + 1), a_index(nz), q_start(n + 1), q_index(qnz), types(n);
    HighsInt num_col = 0, num_row = 0, num_nz = 0, q_nz = 0, sense = kHighsObjSenseMinimize;
    Problem out;
    check(Highs_getModel(highs_, kHighsMatrixFormatRowwise, kHighsHessianFormatTriangular,
                         &num_col, &num_row, &num_nz, &q_nz, &sense, &out.offset, cost.data(),
                         lower.data(), upper.data(), row_lower.data(), row_upper.data(),
                         a_start.data(), a_index.data(), a_value.data(), q_start.data(),
                         q_index.data(), q_value.data(), types.data()),
          "the model could not be read back");
    out.maximise = sense == kHighsObjSenseMaximize;

    std::array<char, kHighsMaximumStringLength + 1> name{};
    out.variables.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        out.variables.push_back(
            Variable{cost[i], lower[i], upper[i], static_cast<VarType>(types[i]), {}});
        if (Highs_getColName(highs_, static_cast<HighsInt>(i), name.data()) == kHighsStatusOk) {
            out.variables.back().name = name.data();
        }
    }
    out.rows.resize(m);
    for (std::size_t r = 0; r < m; ++r) {
        Row& row = out.rows[r];
        row.lower = row_lower[r];
        row.upper = row_upper[r];
        const auto end = r + 1 < m ? static_cast<std::size_t>(a_start[r + 1]) : nz;
        for (auto k = static_cast<std::size_t>(a_start[r]); k < end; ++k) {
            row.entries.emplace_back(a_index[k], a_value[k]);
        }
        if (Highs_getRowName(highs_, static_cast<HighsInt>(r), name.data()) == kHighsStatusOk) {
            row.name = name.data();
        }
    }
    for (std::size_t j = 0; qnz > 0 && j < n; ++j) {
        const auto end = j + 1 < n ? static_cast<std::size_t>(q_start[j + 1]) : qnz;
        for (auto k = static_cast<std::size_t>(q_start[j]); k < end; ++k) {
            if (q_value[k] == 0.0) continue;
            out.quadratic.push_back(
                QuadraticEntry{static_cast<int>(q_index[k]), static_cast<int>(j), q_value[k]});
        }
    }
    return out;
}

void Model::load(const Problem& problem) {
    check(Highs_clearModel(highs_), "the model could not be cleared");
    convexity_known_ = true;
    add_variables(problem.variables);
    add_rows(problem.rows);
    set_maximise(problem.maximise);
    set_offset(problem.offset);
    if (!problem.quadratic.empty()) set_quadratic(problem.quadratic);
}

void Model::read(const std::string& path) {
    check(Highs_readModel(highs_, path.c_str()), "cannot read " + path);
    convexity_known_ = Highs_getHessianNumNz(highs_) == 0;
}

void Model::write(const std::string& path) {
    check(Highs_writeModel(highs_, path.c_str()), "cannot write " + path);
}

} // namespace eta::highs_sidecar
