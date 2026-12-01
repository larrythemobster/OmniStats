import copy
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import sync_rank_thresholds as ranks


class RankDataTests(unittest.TestCase):
    def test_canonical_data_is_valid(self):
        data = ranks.load_data()
        self.assertEqual(len(data["thresholds"]), 9)

    def test_invalid_thresholds_are_rejected(self):
        original = ranks.load_data()
        for change in ("duplicate", "descending", "missing", "float"):
            with self.subTest(change=change), tempfile.TemporaryDirectory() as directory:
                data = copy.deepcopy(original)
                values = data["thresholds"]["2v2"]
                if change == "duplicate":
                    values[1] = values[0]
                elif change == "descending":
                    values[1] = values[0] - 1
                elif change == "missing":
                    values.pop()
                else:
                    values[1] = float(values[1])
                source = Path(directory) / "rank-thresholds.json"
                source.write_text(json.dumps(data), encoding="utf-8")
                with patch.object(ranks, "SOURCE", source), self.assertRaises(ValueError):
                    ranks.load_data()

    def test_check_does_not_overwrite_stale_output(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "generated.txt"
            output.write_text("stale", encoding="utf-8")
            with self.assertRaises(SystemExit):
                ranks.sync(output, "expected", True)
            self.assertEqual(output.read_text(encoding="utf-8"), "stale")


if __name__ == "__main__":
    unittest.main()
