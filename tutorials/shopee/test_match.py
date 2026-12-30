import contextlib
import io
import json
import os
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pandas as pd
from match import evaluate, gallery_queries, matching, split_groups


class SplitTests(unittest.TestCase):
    def setUp(self):
        labels = [i for i in range(50) for _ in range(2)] + [50]
        self.rows = pd.DataFrame({"label_group": labels})

    def test_product_groups_never_cross_splits(self):
        splits = split_groups(self.rows)
        groups = [set(self.rows.iloc[part].label_group) for part in splits]
        self.assertFalse(groups[0] & groups[1])
        self.assertFalse(groups[0] & groups[2])
        self.assertFalse(groups[1] & groups[2])
        self.assertEqual(sum(map(len, splits)), len(self.rows))
        for a, b in zip(splits, split_groups(self.rows)):
            np.testing.assert_array_equal(a, b)

    def test_queries_are_disjoint_and_have_a_gallery_match(self):
        gallery, queries = gallery_queries(self.rows, np.arange(len(self.rows)))
        self.assertFalse(set(gallery) & set(queries))
        self.assertEqual(set(gallery) | set(queries), set(range(len(self.rows))))
        self.assertEqual(len(queries), 50)
        for query in queries:
            self.assertIn(self.rows.label_group[query], set(self.rows.label_group[gallery]))
        self.assertIn(100, gallery)


@unittest.skipUnless(os.environ.get("ASTER_URL"), "set ASTER_URL for integration tests")
class AsterTests(unittest.TestCase):
    def test_retrieval_calibration_and_submission(self):
        labels = np.repeat(np.arange(40), 2)
        rows = pd.DataFrame(
            {
                "posting_id": [f"p{i}" for i in range(len(labels))],
                "title": [f"product{group}" for group in labels],
                "label_group": labels,
            }
        )
        vectors = np.repeat(np.eye(40, dtype=np.float32), 2, axis=0)
        options = dict(
            checkpoint=None, title_weight=1, image_weight=1, word_weight=1, max_matches=10
        )
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            evaluate(SimpleNamespace(split="valid", **options), rows, vectors, vectors)
        self.assertEqual(json.loads(out.getvalue())["top1"]["hybrid"], 1.0)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            matching(SimpleNamespace(command="calibrate", **options), rows, vectors, vectors)
        result = json.loads(out.getvalue())
        self.assertEqual(result["mean_f1"], 1.0)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "submission.csv"
            args = SimpleNamespace(
                command="submit", threshold=result["threshold"], submission=path, **options
            )
            matching(args, rows, vectors, vectors)
            submitted = pd.read_csv(path)
            for i, record in submitted.iterrows():
                self.assertEqual(
                    set(record.matches.split()), {f"p{i // 2 * 2}", f"p{i // 2 * 2 + 1}"}
                )


if __name__ == "__main__":
    unittest.main()
