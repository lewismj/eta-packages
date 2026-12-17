# optim.highs

Linear, whole-number and convex quadratic optimisation for Eta, backed by
[HiGHS](https://highs.dev) `1.16.1` in a native sidecar.

**Not released yet.** The first release will be 0.1.0.

```scheme
(import optim.highs)

;; Make the most of 3x + 5y with x <= 4, 2y <= 12 and 3x + 2y <= 18.
(define m (highs:make-model 'max))
(define x (highs:add-var! m 0 4 3))          ; lower, upper, cost
(define y (highs:add-var! m 0 #f 5))         ; #f is no bound
(highs:add-le! m 12 (list (cons y 2)))
(define r (highs:add-le! m 18 (list (cons x 3) (cons y 2))))

(define s (highs:solve m))
(highs:status s)                             ; optimal
(highs:objective s)                          ; 36.0
(highs:value s y)                            ; 6.0
(vector-ref (highs:duals s) r)               ; 1.0

;; Change it and solve again: HiGHS carries on from where it was.
(highs:set-range! m r #f 20)
(highs:objective (highs:solve m))            ; 38.0
```

[`examples/mandate.eta`](examples/mandate.eta) finds the cheapest trades that
bring a portfolio within its rules, tracking error included, and names the rules
that clash when none will do.

## The model

A model finds the variables that make `cost'x + x'Qx / 2 + offset` smallest, or
largest. Variables and rows are numbered from 0 in the order they are added, and
every `add` returns the (first) number. A row's coefficients are a list of
`(variable . coefficient)`, or a vector with one for every variable. `#f` is no
bound or no limit.

| Models | |
| --- | --- |
| `(highs:make-model)`, `(highs:make-model 'max)` | An empty model |
| `(highs:copy-model m)` | A second one like it |
| `(highs:model->data m)`, `(highs:data->model data)` | To and from plain data, to store or send to another actor |
| `(highs:read-model path)`, `(highs:write-model m path)` | LP and MPS files |
| `(highs:num-vars m)`, `(highs:num-rows m)` | Their number |
| `(highs:model? x)`, `(highs:version)` | |

| Variables | |
| --- | --- |
| `(highs:add-var! m lower upper cost)` | Any value between the bounds |
| `(highs:add-int-var! m lower upper cost)` | Whole numbers |
| `(highs:add-binary-var! m cost)` | 0 or 1 |
| `(highs:add-semi-var! m lower upper cost)` | 0, or between the bounds |
| `(highs:add-vars! m n lower upper cost type)` | `n` at once; each of `lower`, `upper` and `cost` is a value or a vector. `type` is optional |
| `highs:set-cost!`, `highs:set-bounds!`, `highs:set-type!`, `highs:delete-vars!` | Change them |

| Rows | |
| --- | --- |
| `(highs:add-le! m limit coefficients)`, `highs:add-ge!`, `highs:add-eq!` | At most, at least, exactly |
| `(highs:add-range! m lower upper coefficients)` | Between two limits |
| `(highs:add-rows! m rows)` | Many at once, each `(lower upper coefficients)`; faster |
| `highs:set-range!`, `highs:set-coefficient!`, `highs:delete-rows!` | Change them |

| Objective and names | |
| --- | --- |
| `highs:set-sense!`, `highs:set-offset!` | `'min` or `'max`; a constant to add |
| `(highs:set-quadratic! m q)` | `q` is a symmetric matrix, or a list of `(i j value)` |
| `highs:name-var!`, `highs:name-row!`, `highs:find-var`, `highs:find-row` | Names, for files and lookups |

## Solving

`(highs:solve m)` returns a solution: plain data that later changes to the model
do not touch.

| Solutions | |
| --- | --- |
| `highs:status`, `highs:optimal?` | `optimal`, `infeasible`, `unbounded`, `time-limit` and so on. Look here first |
| `highs:objective`, `highs:bound`, `highs:gap` | The objective, the best it could be, and the distance for whole-number models |
| `highs:values`, `(highs:value s var)` | What was found |
| `highs:activity`, `highs:duals`, `highs:reduced-costs` | What each row comes to; what each limit and bound costs. Whole-number models have no duals |
| `highs:iterations`, `highs:nodes`, `highs:seconds` | The work it took |

**"No answer exists" and "ran out of time" are different.** Only `infeasible`
means the first.

`(highs:set-option! m 'time-limit 30)` sets one of
[HiGHS's options](https://ergo-code.github.io/HiGHS/stable/options/definitions/),
with `-` for `_`. Threads are 1 unless set, so that results repeat.
`highs:set-start!`, `highs:basis` and `highs:set-basis!` give a solve a place to
start.

When there is no answer:

- `(highs:find-conflict m groups)` names rows, or groups of rows, that cannot all
  hold, with none to spare. It solves the model once for each group. There may be
  other conflicts.
- `(highs:certificate m)` is a proof that a linear model has no answer: weights
  for the rows that add up to a contradiction. The package does the sum itself,
  in ordinary arithmetic with a margin for rounding.

## What to know

- **Quadratic rows are not supported**, and a quadratic objective cannot be
  combined with whole-number or semi-continuous variables: HiGHS solves neither.
  The example shows how to hold a tracking error with linear rows instead.
- A quadratic objective that is not convex is an error. Up to 3,000 variables the
  package checks this itself, because HiGHS looks only at the diagonal.
- HiGHS's quadratic solver does not finish on very small numbers, such as the
  covariance of daily returns. The package scales the objective for it, unless
  you set `'user-objective-scale` yourself.
- A model belongs to the actor that made it. Send another its `highs:model->data`.
- Errors are tagged `highs:invalid` (an argument that makes no sense) or
  `highs:solver` (trouble inside HiGHS).

## Building

See the [repository's README](../../README.md#building). HiGHS is fetched and
built at its pinned version, linked in, and needs no other library. On its own:

```bat
cmake -S numerics/highs -B build-highs -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:/eta
cmake --build build-highs
ctest --test-dir build-highs --output-on-failure
```

On Linux, build with Clang: set `CC=clang-19` and `CXX=clang++-19`.

## Licence

HiGHS is under the MIT licence. It is built without HiPO, so without the parts
that have other licences for it. Its notices are published with each release.
