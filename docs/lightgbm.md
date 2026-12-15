# LightGBM examples

`ml/lightgbm/examples/lightgbm.eta` · [source](../ml/lightgbm/examples/lightgbm.eta)

Run it with the package on the module path (or as a dependency of a project):

```bash
etai ml/lightgbm/examples/lightgbm.eta
```

Gradient boosting with LightGBM via the `ml.lightgbm` package.
Build a dataset, train a booster, predict, evaluate, and reload from disk.

```scheme
(module cookbook.ml.lightgbm
  (import std.io ml.lightgbm)
  (begin

    ;; Build dataset from feature rows and labels
    (define dataset
      (dataset-from-list
        '((1.0 2.0)
          (1.5 1.2)
          (2.1 0.9))
        '(0.0 1.0 1.0)))

    ;; Create and train a booster
    (define booster (booster-create dataset))
    (train! booster dataset)
    (train! booster dataset)

    ;; Inspect the model
    (println (string-append "num-trees = "
              (number->string (num-trees booster))))

    ;; Predict on new data
    (println (predict booster '(1.2 1.8)))

    ;; Evaluate on training set
    (println (eval booster dataset))

    ;; Feature importance
    (println (feature-importance booster))

    ;; Persist and reload
    (save   booster "model.lgb")
    (define reloaded (load "model.lgb"))
    (println (predict reloaded '(1.2 1.8)))
  ))
```

