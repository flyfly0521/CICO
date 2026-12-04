"""Grouped per-edge aggregate rewrites and their semantic guards."""
from datetime import datetime
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from cico import IndexMiddleware

SCHEMA = Path(__file__).resolve().parents[1] / 'schemas/ldbc-bi.yaml'


class PairAggregates(unittest.TestCase):
    def setUp(self):
        self.mw = IndexMiddleware(SCHEMA, dialect='neo4j')
        self.addCleanup(self.mw.close)

    def register(self, columns, body):
        for name, kind in columns:
            self.mw.apply_ddl(f'ALTER TABLE KNOWS ADD {name} {kind} DEFAULT 0', input_dialect='neug')
        keys = ', '.join(name for name, _ in columns)
        self.mw.register_index([f'FILL KNOWS({keys}) FROM ('
                                f'MATCH (a:PERSON)-[:KNOWS]->(b:PERSON) WITH a,b {body})'],
                               input_dialect='neug')

    def test_directions_must_both_be_covered(self):
        query = '''MATCH (x:Person)-[:KNOWS]-(y:Person),
                    (x)<-[:HAS_CREATOR]-(:Message)-[r:REPLY_OF]-(:Message)-[:HAS_CREATOR]->(y)
                   RETURN id(x) AS source, id(y) AS target, count(r) AS weight'''
        body = '''MATCH ({src})<-[:HASCREATOR]-(c:COMMENT)-[:REPLYOF]->(m:COMMENT:POST)
                         -[:HASCREATOR]->({dst}) RETURN a.id,b.id,count(c)'''
        self.register([('outgoingCount', 'INT64')], body.format(src='a', dst='b'))
        self.assertFalse(self.mw.rewrite(query).rewritten)
        self.register([('incomingCount', 'INT64')], body.format(src='b', dst='a'))
        result = self.mw.rewrite(query)
        self.assertEqual(set(result.indexes), {'KNOWS(outgoingCount)', 'KNOWS(incomingCount)'})
        self.assertIn('id(x) AS source', result.cypher)
        self.assertIn('sum(', result.cypher)
        self.assertIn('> 0', result.cypher)
        self.assertTrue(any(p.startswith('no_self_loop') for p in result.premises))

    def test_gap_requires_the_same_witnesses_and_value(self):
        query = '''MATCH (a:Person)-[:KNOWS]-(b:Person),
                    (a)-[x:STUDY_AT]->(:University)<-[y:STUDY_AT]-(b)
                   RETURN id(a) AS source, id(b) AS target, min(abs(x.classYear-y.classYear))+1 AS weight'''
        body = '''MATCH (a)-[x:STUDYAT]->(:ORGANISATION)<-[y:STUDYAT]-(b)
                  RETURN a.id,b.id,count(x),
                      min(CASE WHEN cast(x.classYear, 'DOUBLE') >= cast(y.classYear, 'DOUBLE')
                          THEN cast(x.classYear, 'DOUBLE') - cast(y.classYear, 'DOUBLE')
                          ELSE cast(y.classYear, 'DOUBLE') - cast(x.classYear, 'DOUBLE') END)'''
        self.register([('pairRows', 'INT64'), ('gap', 'DOUBLE')], body)
        result = self.mw.rewrite(query)
        self.assertEqual(result.indexes, ['KNOWS(pairRows,gap)'])
        self.assertIn('toInteger', result.cypher)
        self.assertFalse(self.mw.rewrite(query.replace(':University', ':Company')).rewritten)
        self.assertFalse(self.mw.rewrite(query.replace('abs(x.classYear-y.classYear)',
                                                      'x.classYear-y.classYear')).rewritten)

    def test_optional_owner_sum_specializes_only_the_rewritten_argument(self):
        self.register([('weightedInteractions', 'DOUBLE')], '''
            MATCH (a)<-[:HASCREATOR]-(m:COMMENT:POST)-[:REPLYOF]-(n:COMMENT:POST)-[:HASCREATOR]->(b)
            WITH a,b,m,n
            MATCH (m)-[:REPLYOF*0..]->(:POST)<-[:CONTAINEROF]-(f:FORUM)
            WHERE f.creationDate >= TIMESTAMP('2012-11-06 00:00:00')
            RETURN a.id,b.id,sum(CASE WHEN label(m)='POST' OR label(n)='POST' THEN 1.0 ELSE 0.5 END)
        ''')
        query = """CALL gds.graph.project.cypher('test', 'MATCH (p:Person) RETURN id(p) AS id',
           'MATCH (a:Person)-[:KNOWS]-(b:Person)
            OPTIONAL MATCH (a)<-[:HAS_CREATOR]-(m:Message)-[:REPLY_OF]-(n:Message)-[:HAS_CREATOR]->(b)
            OPTIONAL MATCH (m)-[:REPLY_OF*0..]->(:Post)<-[:CONTAINER_OF]-(f:Forum)
            WHERE f.creationDate >= datetime({epochmillis: ' + $start.epochMillis + '})
            WITH a,b,sum(CASE WHEN f IS NOT NULL THEN CASE WHEN m:Post OR n:Post THEN 1.0 ELSE 0.5 END
                             ELSE 0.0 END) AS w
            RETURN id(a) AS source,id(b) AS target,1/(w+1) AS weight') YIELD graphName RETURN graphName"""
        self.assertFalse(self.mw.rewrite(query).rewritten)
        self.assertFalse(self.mw.rewrite(query, {'start': datetime(2012, 11, 7)}).rewritten)
        result = self.mw.rewrite(query, {'start': datetime(2012, 11, 6)})
        self.assertEqual(result.indexes, ['KNOWS(weightedInteractions)'])
        self.assertEqual(result.specialized, ['start'])
        self.assertIn('sum(', result.cypher)
        self.assertNotIn('> 0', result.cypher)
        self.assertTrue(any(p.startswith('same_reachable_owner') for p in result.premises))
