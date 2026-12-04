"""A global count over an undirected relationship as two directed counts.

    MATCH P((a)-[r:T]-(b)) [WHERE c] RETURN count(*) AS n, count(x) AS m

The rows of an undirected pattern are the rows of its two directed
orientations: an edge stored a->b matches once as (a)-[r]->(b) and once as
(a)<-[r]-(b) with the endpoints exchanged, and a self-loop matches once in
each orientation, as it matches twice undirected.  A non-DISTINCT count over
the rows is therefore the sum of the counts of the two directed statements:

    MATCH P((a)-[r:T]->(b)) [WHERE c] WITH count(r) AS cico_u_0_0, ...
    OPTIONAL MATCH P((a)<-[r:T]-(b)) [WHERE c] WITH cico_u_0_0, ..., count(r) AS cico_u_0_1, ...
    RETURN cico_u_0_0 + cico_u_0_1 AS n, ...

Each directed statement can read a direction-specific carrier (e.g. LSQB Q2's
forward and reverse counts) without a run-time test of the stored direction,
which Kuzu cannot express: its start_node() of an undirected match follows
the traversal.  The first stage is one global aggregate (one row, COUNT's 0 on
no rows); the second runs once on that row, and OPTIONAL keeps the row when
its orientation has no match (count of the NULL relationship: 0).  count(*)
is counted as count(r): r is never NULL in the original mandatory MATCH.
"""
from .neo4j import render, tokenize

STOP = {'OPTIONAL', 'WITH', 'UNWIND', 'CALL', 'UNION', 'ORDER', 'SKIP', 'LIMIT', 'MERGE', 'CREATE',
        'SET', 'DELETE', 'DETACH', 'REMOVE', 'FOREACH'}


def _top(tokens, word):
    """Depth-0 indexes of keyword `word`."""
    out, depth = [], 0
    for i, t in enumerate(tokens):
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        elif depth == 0 and t.kind == 'ident' and t.upper == word:
            out.append(i)
    return out


def _items(tokens):
    out, cur, depth = [], [], 0
    for t in tokens:
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        if depth == 0 and t.text == ',':
            out.append(cur)
            cur = []
            continue
        cur.append(t)
    out.append(cur)
    return out


def _undirected(tokens):
    """(dash before '[', dash after ']') of the first undirected, single-hop
    relationship pattern `)-[...]-(`."""
    for i in range(1, len(tokens) - 1):
        if tokens[i].text != '-' or tokens[i - 1].text != ')' or tokens[i + 1].text != '[':
            continue
        depth, j = 0, i + 1
        while j < len(tokens):
            depth += tokens[j].text == '['
            depth -= tokens[j].text == ']'
            if depth == 0:
                break
            j += 1
        if j + 2 >= len(tokens) or tokens[j + 1].text != '-' or tokens[j + 2].text != '(':
            continue
        if any(t.text == '*' for t in tokens[i + 1:j]):
            continue
        return i, j + 1
    return None


def _counts(items):
    """[(count argument tokens, alias)] of `count(*) AS a` / `count(x) AS a`."""
    out = []
    for item in items:
        if len(item) < 6 or item[-2].upper != 'AS' or item[0].upper != 'COUNT' or item[1].text != '(':
            return None
        inner = item[2:-3]
        if item[-3].text != ')' or not inner or inner[0].upper == 'DISTINCT':
            return None
        if not (len(inner) == 1 and (inner[0].text == '*' or inner[0].kind == 'ident')):
            return None
        out.append((render(inner), item[-1].text))
    return out


def split(text):
    """The split statement, or None when `text` is not of the shape."""
    tokens = tokenize(text.strip().rstrip(';'))
    if not tokens or tokens[0].upper != 'MATCH':
        return None
    if any(t.kind == 'ident' and t.upper in STOP for t in tokens):
        return None
    if len(_top(tokens, 'MATCH')) != 1 or len(_top(tokens, 'RETURN')) != 1:
        return None
    ret = _top(tokens, 'RETURN')[0]
    body = tokens[:ret]
    if any(t.kind == 'ident' and t.upper in ('EXISTS', 'COUNT') for t in body):
        return None   # a subquery could see the orientation through a bound variable
    returned = tokens[ret + 1:]
    if returned and returned[0].upper == 'DISTINCT':
        return None
    counts = _counts(_items(returned))
    if not counts:
        return None
    found = _undirected(body)
    if found is None:
        return None
    before, after = found
    # An anonymous relationship gets a name, and count(*) counts it: in a
    # mandatory MATCH it is never NULL, so the counts are equal, and the
    # rules match a count of the relationship.
    name = body[before + 2] if body[before + 2].kind == 'ident' else None
    if name is None:
        if any(t.kind == 'ident' and t.text == 'cico_u_r' for t in tokens):
            return None
        body = body[:before + 2] + tokenize('cico_u_r') + body[before + 2:]
        after += 1
        relationship = 'cico_u_r'
    else:
        relationship = name.text
    counts = [(relationship if arg == '*' else arg, alias) for arg, alias in counts]
    forward = render(body[:after] + tokenize('->') + body[after + 1:])
    backward = render(body[:before] + tokenize('<-') + body[before + 1:])
    carried = []
    stages = []
    for d, stage in enumerate((forward, backward)):
        names = [f'cico_u_{k}_{d}' for k in range(len(counts))]
        aggregates = [f'count({arg}) AS {name}' for (arg, _), name in zip(counts, names)]
        # The second stage groups by the first one's counts: OPTIONAL keeps
        # the single row (with counts 0) when its orientation has no match.
        stages.append(f'{"OPTIONAL " if d else ""}{stage} WITH {", ".join(carried + aggregates)}')
        carried += names
    total = ', '.join(f'cico_u_{k}_0 + cico_u_{k}_1 AS {alias}' for k, (_, alias) in enumerate(counts))
    return ' '.join(stages) + f' RETURN {total}'

