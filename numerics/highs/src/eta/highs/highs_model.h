#pragma once

/**
 * @file highs_model.h
 * @brief A HiGHS model that lives between solves. Knows nothing of Eta.
 *
 * Every failure is a ModelError. Variables and rows are numbered from 0 in
 * the order they were added; deleting some renumbers those after them.
 */

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace eta::highs_sidecar {

/// What went wrong: the caller's argument, or the solver.
enum class ErrorKind { Invalid, Solver };

class ModelError : public std::runtime_error {
public:
    ModelError(const ErrorKind kind, const std::string& message)
        : std::runtime_error(message), kind(kind) {}
    ErrorKind kind;
};

/// With the values of HiGHS's kHighsVarType constants.
enum class VarType : int { Continuous = 0, Integer = 1, SemiContinuous = 2, SemiInteger = 3 };

struct Variable {
    double cost{0.0};
    double lower{0.0};
    double upper{0.0};
    VarType type{VarType::Continuous};
    std::string name{};
};

/// lower <= the sum of coefficient * variable <= upper.
struct Row {
    double lower{0.0};
    double upper{0.0};
    std::vector<std::pair<int, double>> entries{};
    std::string name{};
};

/// Q(i, j) = Q(j, i) = value. The objective has x'Qx / 2.
struct QuadraticEntry {
    int i{0};
    int j{0};
    double value{0.0};
};

/// A whole problem as plain data.
struct Problem {
    bool maximise{false};
    double offset{0.0};
    std::vector<Variable> variables{};
    std::vector<Row> rows{};
    std::vector<QuadraticEntry> quadratic{};
};

using OptionValue = std::variant<bool, int, double, std::string>;

struct Solution {
    std::string status;
    std::optional<double> objective{};  ///< Of the values found, if any were.
    std::optional<double> bound{};      ///< No solution can do better than this.
    std::optional<double> gap{};        ///< Relative, for whole-number models.
    std::vector<double> values{};       ///< Empty when none were found.
    std::vector<double> activity{};     ///< Each row's value.
    std::vector<double> duals{};        ///< Of the rows. Empty when there are none.
    std::vector<double> reduced_costs{};
    std::int64_t iterations{0};
    std::int64_t nodes{0};
    double seconds{0.0};
};

/// Proof that no point meets every row and bound: the rows, added up with
/// `weights`, must come to at least `least` by their own limits, and can come
/// to at most `most` by the variables' bounds, and least > most.
struct Certificate {
    std::vector<double> weights{};
    double least{0.0};
    double most{0.0};
};

/// Basis statuses as kHighsBasisStatus constants.
struct Basis {
    std::vector<int> variables{};
    std::vector<int> rows{};
};

class Model {
public:
    Model();
    ~Model();
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

    [[nodiscard]] static const char* version();

    [[nodiscard]] int num_variables() const;
    [[nodiscard]] int num_rows() const;

    /// Each returns the index of the first one added.
    int add_variables(const std::vector<Variable>& variables);
    int add_rows(std::vector<Row> rows);
    void delete_variables(std::vector<int> indices);
    void delete_rows(std::vector<int> indices);

    void set_cost(int variable, double cost);
    void set_bounds(int variable, double lower, double upper);
    void set_type(int variable, VarType type);
    void set_range(int row, double lower, double upper);
    void set_coefficient(int row, int variable, double value);
    void set_maximise(bool maximise);
    void set_offset(double offset);
    /// Replaces the quadratic part; none when empty.
    void set_quadratic(const std::vector<QuadraticEntry>& entries);

    void set_variable_name(int variable, const std::string& name);
    void set_row_name(int row, const std::string& name);
    [[nodiscard]] std::optional<int> find_variable(const std::string& name) const;
    [[nodiscard]] std::optional<int> find_row(const std::string& name) const;

    /// Numbers are converted to the option's own type.
    void set_option(const std::string& name, const OptionValue& value);
    [[nodiscard]] OptionValue option(const std::string& name) const;
    /// Those set so far, in order.
    [[nodiscard]] const std::vector<std::pair<std::string, OptionValue>>& options() const {
        return options_;
    }

    [[nodiscard]] Solution solve();
    /// Somewhere to start from: a value for each variable.
    void set_start(const std::vector<double>& values);
    [[nodiscard]] std::optional<Basis> basis() const;
    void set_basis(const Basis& basis);
    /// Nothing, when there is no proof of this kind.
    [[nodiscard]] std::optional<Certificate> certificate();

    [[nodiscard]] Problem problem() const;
    /// Replaces the whole problem. Options stay.
    void load(const Problem& problem);

    void read(const std::string& path);
    void write(const std::string& path);

private:
    void check(int status, const std::string& what) const;
    void need_variable(int variable) const;
    void need_row(int row) const;
    void need_convex();
    [[nodiscard]] bool has_whole_numbers() const;
    [[nodiscard]] int objective_scale() const;

    void* highs_{nullptr};
    /// The last error HiGHS logged, kept by its log callback.
    mutable std::string last_error_{};
    std::vector<std::pair<std::string, OptionValue>> options_{};
    bool convexity_known_{true};
};

} // namespace eta::highs_sidecar
