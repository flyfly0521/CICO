"""TPC-H shapes and the dialect conversions they need (final-test rewrite set).

Schema: schemas/tpch.yaml (the experiment docs' NeuG import config, which the
Kuzu and Neo4j imports also use); Neo4j mapping profiles/tpch-neo4j.yaml."""
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from cico import IndexMiddleware  # noqa: E402
from cico.dialects.neug import KuzuDialect, NeugDialect  # noqa: E402
from cico.errors import Unsupported  # noqa: E402
from cico.neo4j import neo4j_profile, render, tokenize  # noqa: E402
from cico.normalize import regex_contains  # noqa: E402

SCHEMA = ROOT / 'schemas/tpch.yaml'
MAPPING = ROOT / 'profiles/tpch-neo4j.yaml'

MONTH_REV = """FILL Part(tpchMonthRev) FROM (
  MATCH (l:Lineitem)-[:L_PART]->(p:Part)
  WHERE l.shipdate >= CAST('1996-07-01' AS DATE) AND l.shipdate < CAST('1996-08-01' AS DATE)
  RETURN p.id, sum(l.extendedprice * (1.0 - l.discount)))"""
ORDER_COUNT = """FILL Customer(tpchOrderCntFiltered) FROM (
  MATCH (o:Orders)-[:O_CUST]->(c:Customer)
  WHERE NOT o.comment CONTAINS 'pending.*accounts'
  RETURN c.id, count(*))"""
NATION = """FILL Supplier(tpchNationR) FROM (
  MATCH (s:Supplier)-[:S_NATION]->(n:Nation) RETURN s.id, n.name)"""


def session(system):
    if system == 'neo4j':
        return IndexMiddleware(SCHEMA, profile=neo4j_profile(MAPPING))
    return IndexMiddleware(SCHEMA, dialect=system)


def register(mw, *fills):
    for statement in [f"ALTER TABLE Part ADD IF NOT EXISTS tpchMonthRev DOUBLE DEFAULT 0.0",
                      "ALTER TABLE Customer ADD IF NOT EXISTS tpchOrderCntFiltered INT64 DEFAULT 0",
                      "ALTER TABLE Supplier ADD IF NOT EXISTS tpchNationR STRING DEFAULT ''"]:
        mw.execute(statement)
    for fill in fills:
        r = mw.execute(fill)
        assert r.ok, (r.reason, r.detail)


class RegexContains(unittest.TestCase):
    def test_regex_of_a_contained_pattern_is_internal_contains(self):
        out = render(regex_contains(tokenize("MATCH (o) WHERE NOT (o.c =~ '.*w1.*w2.*') RETURN o")))
        self.assertIn("o.c CONTAINS 'w1.*w2'", out)

    def test_regex_parameter_needs_its_value(self):
        with self.assertRaisesRegex(Unsupported, 'needs literal'):
            regex_contains(tokenize('MATCH (o) WHERE o.c =~ $p RETURN o'))

    def test_substring_with_regex_metacharacters_is_refused(self):
        # internal CONTAINS is a regex match; Kuzu/Neo4j CONTAINS a substring test
        with self.assertRaises(Unsupported):
            regex_contains(tokenize("MATCH (o) WHERE o.c CONTAINS 'a.b' RETURN o"))
        self.assertIn("CONTAINS 'ab'", render(regex_contains(tokenize("MATCH (o) WHERE o.c CONTAINS 'ab' RETURN o"))))


class DateLiterals(unittest.TestCase):
    def test_kuzu_and_neug_print_dates_as_casts(self):
        for dialect in (KuzuDialect(), NeugDialect()):
            self.assertEqual(dialect.temporal_literal('DATE', '1995-01-01'), "CAST('1995-01-01' AS DATE)")


@unittest.skipUnless(SCHEMA.is_file(), 'schemas/tpch.yaml')
class TpchRewrites(unittest.TestCase):
    Q14 = """MATCH (l:Lineitem)-[:L_PART]->(p:Part)
WHERE l.shipdate >= {d1} AND l.shipdate < {d2}
WITH p, sum(l.extendedprice * (1.0 - l.discount)) AS revenue
RETURN 100.0 * sum(CASE WHEN p.type STARTS WITH 'PROMO' THEN revenue ELSE 0.0 END) / sum(revenue) AS promo"""

    def test_sum_read_keeps_only_anchors_with_a_group(self):
        # A part without a shipment in the window has no row in the original.
        with session('neug') as mw:
            register(mw, MONTH_REV)
            r = mw.execute(self.Q14.format(d1="CAST('1996-07-01' AS DATE)", d2="CAST('1996-08-01' AS DATE)"))
            self.assertTrue(r.rewritten, r.detail)
            self.assertRegex(r.cypher, r'p\.__neug_fill_state_n_rows_\w+ > 0')
            self.assertIn('tpchMonthRev', r.cypher)

    def test_neo4j_date_function_matches_the_fill_window(self):
        with session('neo4j') as mw:
            register(mw, MONTH_REV)
            r = mw.execute(self.Q14.format(d1='date($date)', d2='date($dateEnd)'),
                           parameters={'date': '1996-07-01', 'dateEnd': '1996-08-01'})
            self.assertTrue(r.rewritten, r.detail)
            self.assertEqual(sorted(r.specialized), ['date', 'dateEnd'])

    def test_neo4j_single_match_conditional_sum_reads_the_fill(self):
        query = """MATCH (l:Lineitem)-[:L_PART]->(p:Part)
USING SCAN l:Lineitem
WHERE l.shipdate >= date($date) AND l.shipdate < date($dateEnd)
RETURN 100.0 * sum(CASE WHEN p.type STARTS WITH 'PROMO'
                       THEN l.extendedprice * (1.0 - l.discount) ELSE 0.0 END)
       / sum(l.extendedprice * (1.0 - l.discount)) AS promo_revenue"""
        parameters = {'date': '1996-07-01', 'dateEnd': '1996-08-01'}
        with session('neo4j') as mw:
            register(mw, MONTH_REV)
            result = mw.execute(query, parameters=parameters)
            self.assertTrue(result.rewritten, result.to_dict())
            self.assertEqual(result.indexes, ['Part(tpchMonthRev)'])
            self.assertRegex(result.cypher, r'p\.__neug_fill_state_n_rows_\w+ > 0')
            self.assertNotIn('Lineitem', result.cypher)
            per_line_condition = query.replace("p.type STARTS WITH 'PROMO'",
                                               "l.returnflag STARTS WITH 'R'")
            self.assertFalse(mw.execute(per_line_condition, parameters=parameters).rewritten)

    def test_kuzu_regex_parameter_reads_the_neug_contains_fill(self):
        q = """MATCH (c:Customer) OPTIONAL MATCH (c)<-[:O_CUST]-(o:Orders)
WHERE NOT (o.comment =~ $commentPattern)
WITH c, count(o) AS c_count RETURN c_count, count(*) AS custdist"""
        with session('kuzu') as mw:
            register(mw, ORDER_COUNT)
            r = mw.execute(q, parameters={'commentPattern': '.*pending.*accounts.*'})
            self.assertTrue(r.rewritten, r.detail)
            self.assertIn('tpchOrderCntFiltered', r.cypher)
            # another pattern is another set of orders: no index
            r = mw.execute(q, parameters={'commentPattern': '.*special.*requests.*'})
            self.assertFalse(r.rewritten)

    def test_replaced_unaliased_column_keeps_its_name(self):
        with session('neug') as mw:
            register(mw, NATION)
            r = mw.execute("MATCH (s:Supplier)-[:S_NATION]->(n:Nation) RETURN s.id, n.name")
            self.assertTrue(r.rewritten, r.detail)
            self.assertIn('s.tpchNationR AS `n.name`', r.cypher)


@unittest.skipUnless(SCHEMA.is_file(), 'schemas/tpch.yaml')
class EmbeddedProcedureQueries(unittest.TestCase):
    PREFIX = 'MATCH (s:Supplier)-[:S_NATION]->(n:Nation) WITH s, n.name AS nation '

    def check(self, call, expect_inner):
        with session('neo4j') as mw:
            register(mw, NATION)
            r = mw.execute(self.PREFIX + call + ' RETURN s.id AS sid, nation, graphName')
            self.assertTrue(r.rewritten, r.detail)
            # the QueryPart before the GDS call is rewritten as well; the
            # mandatory S_NATION match keeps only suppliers with a FILL group
            self.assertRegex(r.cypher, r'^MATCH \(s:Supplier\)( WHERE \(s\.__neug_fill_state_n_rows_\w+ > 0\))? '
                                       r'WITH s, s\.tpchNationR AS nation CALL gds\.')
            self.assertEqual(r.cypher.count('tpchNationR'), 2 if expect_inner else 1)

    def test_outer_part_rewritten_when_the_projection_is_not(self):
        self.check("CALL gds.graph.project.cypher('g', 'MATCH (x:Part) RETURN id(x) AS id', "
                   "'MATCH (x:Part)<-[:PS_PART]-(y:PartSupp) RETURN id(x) AS source, id(y) AS target') "
                   "YIELD graphName", False)

    def test_outer_part_and_projection_rewritten(self):
        self.check("CALL gds.graph.project.cypher('g', 'MATCH (x:Supplier) RETURN id(x) AS id', "
                   "'MATCH (x:Supplier)-[:S_NATION]->(m:Nation) WITH x, m.name AS nm "
                   "RETURN id(x) AS source, id(x) AS target, size(nm) AS w') YIELD graphName", True)


if __name__ == '__main__':
    unittest.main()
