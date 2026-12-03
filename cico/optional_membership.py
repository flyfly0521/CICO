"""List membership filters of an OPTIONAL MATCH as an UNWIND anchor.

    ... L ... OPTIONAL MATCH P(v) WHERE v IN L AND rest
    WITH k1, ..., agg1(DISTINCT x), ...

The NeuG planner cannot evaluate an OPTIONAL MATCH predicate that correlates
an outer list with an inner variable (LIST_CONTAINS(L, v)).  The statement
is rewritten into the form NeuG's own BI4 uses:

    ... L ... UNWIND L AS v OPTIONAL MATCH P(v) WHERE rest
    WITH k1, ..., agg1(DISTINCT x), ...

Equivalence.  Fix an input row r.  Before, r yields the matches M(r) of P
with v in L, or one NULL-extended row when M(r) is empty.  After, r yields,
for each element e of L, the matches of P with v = e (or one NULL-extended
row).  The union over e of the non-NULL rows is M(r) (each match once per
occurrence of its v in L).  The WITH that follows groups by keys bound
before the OPTIONAL MATCH and aggregates only with duplicate- and
NULL-insensitive functions (count/collect DISTINCT, min, max), so the extra
copies and the extra NULL rows leave every group's values unchanged; a
group exists after iff r existed before, provided L is non-empty on r (an
UNWIND of an empty list drops the row).  Non-emptiness is proved from the
text: L was unwound after it was defined (rows of an UNWIND of an empty
list do not exist) and is only carried by name since, or L is a
`collect(n)` of a mandatory MATCH variable in a grouped WITH.
"""
from .neo4j import render, tokenize

CLAUSES = {'MATCH', 'OPTIONAL', 'WITH', 'RETURN', 'UNWIND', 'CALL', 'UNION', 'WHERE', 'ORDER', 'SKIP', 'LIMIT'}
INSENSITIVE = {'MIN', 'MAX'}


def _depth0_clause_end(tokens, start):
    """Index of the next depth-0 clause keyword after `start` (or len)."""
    depth, i = 0, start
    while i < len(tokens):
        t = tokens[i]
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        elif depth == 0 and t.kind == 'ident' and t.upper in CLAUSES - {'WHERE'} and i > start:
            return i
        i += 1
    return i


def _split_top(tokens, word):
    """Split tokens at depth-0 occurrences of keyword `word` (or punct)."""
    out, cur, depth = [], [], 0
    for t in tokens:
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        if depth == 0 and (t.upper == word if t.kind == 'ident' else t.text == word):
            out.append(cur)
            cur = []
            continue
        cur.append(t)
    out.append(cur)
    return out


def _pattern_vars(tokens):
    """Variables declared by node/relationship patterns in `tokens`."""
    names = set()
    for i, t in enumerate(tokens):
        if t.text in ('(', '[') and i + 1 < len(tokens) and tokens[i + 1].kind == 'ident':
            nxt = tokens[i + 2].text if i + 2 < len(tokens) else ''
            if nxt in (')', ']', ':', '{', '*'):
                names.add(tokens[i + 1].text)
    return names


def _items(tokens):
    return [item for item in _split_top(tokens, ',') if item]


def _insensitive_aggregate(item):
    """`f(DISTINCT x) [AS a]` with f count/collect, or min/max(x) [AS a]."""
    if len(item) < 4 or item[0].kind != 'ident' or item[1].text != '(':
        return False
    name = item[0].upper
    if name in ('COUNT', 'COLLECT'):
        return item[2].upper == 'DISTINCT'
    return name in INSENSITIVE


def _bound_before(prefix):
    """Names bound by the clauses before the OPTIONAL MATCH (rough: pattern
    variables, AS aliases and plain WITH items)."""
    names = _pattern_vars(prefix)
    for i, t in enumerate(prefix):
        if t.upper == 'AS' and i + 1 < len(prefix) and prefix[i + 1].kind == 'ident':
            names.add(prefix[i + 1].text)
    return names


def _non_empty(prefix, name):
    """L is non-empty on every row reaching the end of `prefix`."""
    # the clause that last defined `name` (`... AS name`)
    defined = max((i for i, t in enumerate(prefix)
                   if t.upper == 'AS' and i + 1 < len(prefix) and prefix[i + 1].text == name
                   and not (i >= 2 and prefix[i - 2].upper == 'UNWIND')), default=None)
    if defined is None:
        return False
    # (a) unwound after its definition, and every later WITH carries it by name
    unwound = [i for i in range(defined, len(prefix) - 2)
               if prefix[i].upper == 'UNWIND' and prefix[i + 1].text == name and prefix[i + 2].upper == 'AS']
    if unwound:
        for i in range(unwound[0], len(prefix)):
            if prefix[i].kind == 'ident' and prefix[i].upper == 'WITH':
                end = _depth0_clause_end(prefix, i)
                items = _items(prefix[i + 1:end])
                if items and items[0] and items[0][0].upper == 'DISTINCT':
                    items[0] = items[0][1:]
                if not any(len(it) == 1 and it[0].text == name for it in items):
                    return False
        return True
    # (b) WITH k, ..., collect(n) AS name, n a mandatory MATCH variable, k a grouping key
    start = max(i for i in range(defined + 1) if prefix[i].upper == 'WITH')
    items = _items(prefix[start + 1:_depth0_clause_end(prefix, start)])
    keys = [it for it in items if not (len(it) > 2 and it[1].text == '(')]
    target = [it for it in items if len(it) >= 6 and it[0].upper == 'COLLECT' and it[-1].text == name]
    if not keys or not target or len(target[0]) != 6 or target[0][2].kind != 'ident':
        return False
    collected = target[0][2].text
    clause = max((i for i in range(start) if prefix[i].upper == 'MATCH'), default=None)
    if clause is None or clause > 0 and prefix[clause - 1].upper == 'OPTIONAL':
        return False
    return collected in _pattern_vars(prefix[clause:start])


def unwind_membership(text):
    """The rewritten statement, or `text` unchanged."""
    tokens = tokenize(text)
    for i in range(len(tokens) - 1):
        if not (tokens[i].upper == 'OPTIONAL' and tokens[i + 1].upper == 'MATCH'):
            continue
        end = _depth0_clause_end(tokens, i + 1)
        clause = tokens[i + 2:end]
        parts = _split_top(clause, 'WHERE')
        if len(parts) != 2:
            continue
        pattern, predicate = parts
        conjuncts = _split_top(predicate, 'AND')
        prefix = tokens[:i]
        before = _bound_before(prefix)
        inner = _pattern_vars(pattern) - before
        found = None
        for k, c in enumerate(conjuncts):
            if len(c) == 3 and c[1].upper == 'IN' and c[0].kind == 'ident' and c[2].kind == 'ident' \
                    and c[0].text in inner and c[2].text in before:
                found = k
                break
        if found is None:
            continue
        var, lst = conjuncts[found][0].text, conjuncts[found][2].text
        if end >= len(tokens) or tokens[end].upper != 'WITH':
            continue
        with_end = _depth0_clause_end(tokens, end)
        items = _items(tokens[end + 1:with_end])
        if not items or items[0][0].upper == 'DISTINCT':
            continue
        ok = True
        for item in items:
            core = item[:-2] if len(item) > 2 and item[-2].upper == 'AS' else item
            if _insensitive_aggregate(core):
                continue
            used = {t.text for t in core if t.kind == 'ident'}
            if used & inner:
                ok = False
                break
        if not ok or not _non_empty(prefix, lst):
            continue
        rest = _join_and([c for k, c in enumerate(conjuncts) if k != found])
        new = tokenize(f'UNWIND {lst} AS {var} OPTIONAL MATCH')
        new[0].ws = ' '
        out = tokens[:i] + new + pattern + (tokenize(' WHERE') + rest if rest else []) + tokens[end:]
        return render(out)
    return text


def _and():
    return tokenize(' AND')[0]


def _join_and(conjuncts):
    out = []
    for k, c in enumerate(conjuncts):
        if k:
            out.append(_and())
        out += c
    return out
