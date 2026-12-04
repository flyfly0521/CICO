"""Kuzu 0.10 compatibility of printed statements (cico.kuzu_compat)."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from cico.kuzu_compat import distinct_projection_columns as fix


class RepeatedProjectionItems(unittest.TestCase):
    def test_repeated_column_read_from_unwind_copy(self):
        self.assertEqual(
            fix("MATCH (a) WITH count(*) AS n RETURN n AS p, n AS q, n + 1 AS r"),
            "MATCH (a) WITH count(*) AS n UNWIND [n] AS cico_k1 RETURN n AS p, cico_k1 AS q, n + 1 AS r")

    def test_distinct_order_and_with(self):
        self.assertEqual(
            fix("MATCH (a) WITH sum(a.x) AS t WITH DISTINCT t AS u, t AS v RETURN u ORDER BY u"),
            "MATCH (a) WITH sum(a.x) AS t UNWIND [t] AS cico_k1 WITH DISTINCT t AS u, cico_k1 AS v "
            "RETURN u ORDER BY u")

    def test_copy_name_avoids_existing_names(self):
        self.assertIn("UNWIND [n] AS cico_k2",
                      fix("MATCH (cico_k1) WITH count(*) AS n RETURN n AS p, n AS q"))

    def test_unchanged(self):
        for text in ("MATCH (a) RETURN a.x AS p, a.x AS q",           # not a bare variable
                     "MATCH (a) WHERE a.s STARTS WITH x RETURN a",   # an operator, not a clause
                     "MATCH (a) WITH a, count(*) AS n RETURN n, a"):
            self.assertEqual(fix(text), text)

    def test_idempotent(self):
        once = fix("MATCH (a) WITH min(a.x) AS t RETURN t AS p, t AS q, t AS r")
        self.assertEqual(once.count("UNWIND"), 2)
        self.assertEqual(fix(once), once)


if __name__ == "__main__":
    unittest.main()
