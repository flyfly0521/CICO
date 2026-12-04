"""Kuzu 0.10: a projection item repeated over one aggregated column.

    MATCH (a:Account) WITH sum(a.x) AS t RETURN t AS p, t AS q

Kuzu 0.10 cannot project one column produced by an aggregation twice in a
later WITH / RETURN: for SUM, MIN and similar aggregates the statement fails
to bind ("contains nested aggregation" / "Cannot evaluate expression with
type PROPERTY"); for COUNT it binds and returns a wrong value (1 instead of
the row count).  A rewrite produces such a projection when several
aggregates of the input have one value after the rewrite (product
factoring: count(src) and count(dst) are both the row count).

Every further occurrence of a variable projected as a bare item is read
from a copy bound by an UNWIND of a one-element list right before the
projection, which Kuzu evaluates correctly:

    ... WITH sum(a.x) AS t UNWIND [t] AS cico_k1 RETURN t AS p, cico_k1 AS q

Equivalence: UNWIND [x] AS c turns every row into exactly one row, with c
equal to x (a NULL x too: [NULL] has one element).  So the rows, their
order and every column are unchanged; the projection's items keep their
names.  The transformation is applied to the printed target text after the
verification guard, and is idempotent (no bare item repeats afterwards).
"""
from .neo4j import render, tokenize

CLAUSES = {'MATCH', 'OPTIONAL', 'WITH', 'RETURN', 'UNWIND', 'CALL', 'UNION', 'WHERE', 'ORDER', 'SKIP',
           'LIMIT', 'CREATE', 'MERGE', 'SET', 'DELETE', 'DETACH', 'REMOVE', 'FOREACH'}
PREFIX = 'cico_k'


def _is_clause(tokens, i):
    t = tokens[i]
    if t.kind != 'ident' or t.upper not in CLAUSES:
        return False
    # `STARTS WITH` / `ENDS WITH` are operators
    return not (t.upper == 'WITH' and i > 0 and tokens[i - 1].upper in ('STARTS', 'ENDS'))


def _clauses(tokens):
    """[(keyword index, end index)] of the depth-0 clauses."""
    starts, depth = [], 0
    for i, t in enumerate(tokens):
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        elif depth == 0 and _is_clause(tokens, i):
            starts.append(i)
    return [(s, starts[k + 1] if k + 1 < len(starts) else len(tokens)) for k, s in enumerate(starts)]


def _items(tokens, start, end):
    """[(first, last)] token index ranges of the items of tokens[start:end]."""
    out, first, depth = [], start, 0
    for i in range(start, end):
        t = tokens[i]
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        elif depth == 0 and t.text == ',':
            out.append((first, i))
            first = i + 1
    out.append((first, end))
    return [(a, b) for a, b in out if a < b]


def distinct_projection_columns(text):
    """`text` with every repeated bare projection item read from a copy."""
    tokens = tokenize(text)
    taken = {t.text for t in tokens if t.kind in ('ident', 'quoted')}
    counter = 0
    inserts = []          # (keyword index, [(source token, copy name)])
    for keyword, end in _clauses(tokens):
        if tokens[keyword].upper not in ('WITH', 'RETURN'):
            continue
        start = keyword + 1
        if start < end and tokens[start].upper == 'DISTINCT':
            start += 1
        seen, copies = set(), []
        for first, last in _items(tokens, start, end):
            item = tokens[first:last]
            bare = item[0].kind in ('ident', 'quoted') and (
                len(item) == 1 or len(item) == 3 and item[1].upper == 'AS')
            if not bare:
                continue
            name = item[0].text
            if name not in seen:
                seen.add(name)
                continue
            counter += 1
            while f'{PREFIX}{counter}' in taken:
                counter += 1
            copy = f'{PREFIX}{counter}'
            taken.add(copy)
            copies.append((name, copy))
            item[0].text = copy if len(item) == 3 else f'{copy} AS {name}'
            item[0].kind = 'ident'
        if copies:
            inserts.append((keyword, copies))
    for keyword, copies in reversed(inserts):
        new = tokenize(' '.join(f'UNWIND [{name}] AS {copy}' for name, copy in copies) + ' ')
        new[0].ws = tokens[keyword].ws
        tokens[keyword].ws = ' '
        tokens[keyword:keyword] = new
    return render(tokens) if inserts else text
