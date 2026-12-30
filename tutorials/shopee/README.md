# Product matching on Shopee

Train separate title and image representations with
[PyTorch Metric Learning](https://kevinmusgrave.github.io/pytorch-metric-learning/),
then search both vectors and title words with Aster. The encoders are frozen;
the small projection layers learn from product-group labels.

You need Python 3.11 or newer, a GPU for practical embedding time, Aster 1.9.1,
and the files from the
[Shopee competition](https://www.kaggle.com/competitions/shopee-product-matching/data).
Accept the competition rules and download and extract its data yourself. Keep
the data and generated files outside the repository.

```bash
python -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
python match.py extract --data /path/to/shopee --features /path/to/features.npz
python match.py train --data /path/to/shopee --features /path/to/features.npz --output /path/to/checkpoints
python match.py evaluate --data /path/to/shopee --features /path/to/features.npz --split valid
python match.py evaluate --data /path/to/shopee --features /path/to/features.npz --split valid --checkpoint /path/to/checkpoints/epoch-3.pt
python match.py evaluate --data /path/to/shopee --features /path/to/features.npz --split test --checkpoint /path/to/checkpoints/epoch-3.pt
```

Set `ASTER_URL` if the server is not at `http://127.0.0.1:8080`. Each evaluation
creates a uniquely named collection and deletes it when finished. The first
evaluation uses pretrained representations without learned projections. Compare
the checkpoints on validation, choose one there, and run test only once.

For a competition submission, tune a hybrid-score threshold on the validation
groups, then encode the competition test files and use that threshold:

```bash
python match.py calibrate --data /path/to/shopee --features /path/to/features.npz --checkpoint /path/to/checkpoints/epoch-3.pt
python match.py extract --dataset test --data /path/to/shopee --features /path/to/test-features.npz
python match.py submit --dataset test --data /path/to/shopee --features /path/to/test-features.npz --checkpoint /path/to/checkpoints/epoch-3.pt --threshold THE_VALIDATION_THRESHOLD --submission /path/to/submission.csv
```

Omit `--checkpoint` from both commands if validation selected the pretrained
baseline. Calibration reports mean per-listing F1, including the query itself,
with at most 50 matches per listing. The same candidate limit and score
threshold must be used at submission time. Hybrid scores are rank-fusion
scores, not calibrated probabilities. Competition test data and gallery size
may differ from validation, so the chosen threshold may not transfer.
`--title-weight`, `--image-weight` and `--word-weight` control the three
branches and default to one. If you change them on validation, use the same
weights for calibration, test and submission.

`label_group` is split 80/10/10 by product, not by listing: a product used to
train the projections cannot appear in validation or test. For each held-out
group with at least two listings, one listing is a query and the rest are in
the gallery. Singletons remain in the gallery as distractors. Top-1 is the
fraction of queries whose first result has the same label. The query itself is
never indexed. Title, image, two-vector fusion and hybrid with title words are
reported separately.

The top-1 experiment is not the competition's set-based F1 score. Calibration
also reports F1, but on a held-out portion of the training data rather than
the competition's hidden test. Top-1 does not measure rejection of queries with
no match.
The split is by label, not by image hash or time; duplicate content across
groups can still make the estimate optimistic.

With the defaults on an Apple M4 and Aster 1.9.1, epoch 3 had 90.0% hybrid
top-1 on 1,101 validation queries and 89.9% on 1,102 held-out test queries.
The pretrained hybrid baseline was 84.4% on validation. The validation-only
F1 calibration reached 0.799 with threshold 0.0430327868852459. These are
local results, not competition leaderboard scores.

Run the split tests with `python -m unittest -v`; set `ASTER_URL` to include
the integration test against a running server.
