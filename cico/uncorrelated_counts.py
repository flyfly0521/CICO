"""Uncorrelated COUNT { } / EXISTS { } subqueries as leading count stages.

    <query, whose clause C uses count { MATCH P_k WHERE c_k } (k = 0..n-1)>

A subquery that reads no variable of the enclosing statement has one value
for the whole statement: the number of rows of `MATCH P_k WHERE c_k`.  It
is computed once, before the statement, and carried as a constant:

    MATCH P_0 WHERE c_0 WITH count(w_0) AS cico_h0
    OPTIONAL MATCH P_1 WHERE c_1 WITH cico_h0, count(w_1) AS cico_h1
    ...
    <query, every WITH before C also carrying cico_h0.., C using cico_hk>

w_k is a named node of P_k: never NULL on a row of the mandatory MATCH,
so count(w_k) is the row count; in the OPTIONAL stages it is NULL exactly
on the null-extended row, so a pattern without match counts 0 there.  The
first stage is a global aggregate (one row); every later stage keeps that
single row (OPTIONAL), so the statement runs once on one row carrying the
constants.  Adding a constant to a WITH does not change its rows: as a
grouping key it is the same in every group, so the statement is rejected
when a carrying WITH would turn a global aggregate (no key, one row on no
input) into a grouped one.  EXISTS { } is cico_hk > 0.

Each stage is then a global count a per-node or per-edge count index can
replace (LSQB Q4/Q5/Q7/Q8 in Kuzu, which writes the union of labels as a
sum of count subqueries).
"""
from .neo4j import render, tokenize
from .syntax import closing

AGGREGATES = {'COUNT', 'SUM', 'AVG', 'MIN', 'MAX', 'COLLECT', 'STDEV', 'STDEVP'}
TOP_CLAUSES = {'MATCH', 'OPTIONAL', 'WITH', 'RETURN', 'UNWIND', 'WHERE', 'ORDER', 'SKIP', 'LIMIT'}
REJECT = {'UNION', 'CALL', 'MERGE', 'CREATE', 'SET', 'DELETE', 'DETACH', 'REMOVE', 'FOREACH'}
PATTERN_PUNCT = {'-', '<-', '->', ','}


def _regions(tokens):
    """(start, end, pattern, predicate, exists) of depth-0 COUNT/EXISTS { }."""
    out, depth, i = [], 0, 0
    while i < len(tokens):
        t = tokens[i]
        if t.kind == 'ident' and t.upper in ('COUNT', 'EXISTS') and i + 1 < len(tokens) \
                and tokens[i + 1].text == '{' and not (i and tokens[i - 1].text == '.'):
            hi = closing(tokens, i + 1)
            if depth == 0:
                out.append((i, hi + 1, tokens[i + 2:hi], t.upper == 'EXISTS'))
            i = hi + 1
            continue
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        i += 1
    return out


def _split_body(body):
    """(pattern, predicate) of `[MATCH] pattern [WHERE predicate]`, or None."""
    if body and body[0].upper == 'MATCH':
        body = body[1:]
    i, pattern, predicate = 0, body, []
    while i < len(body):
        if body[i].text in ('(', '[', '{'):
            i = closing(body, i) + 1
            continue
        if body[i].kind == 'ident' and body[i].upper == 'WHERE':
            pattern, predicate = body[:i], body[i + 1:]
            break
        i += 1
    # one pattern list: node and relationship groups joined by arrows/commas
    i = 0
    if not pattern or pattern[0].text != '(':
        return None
    while i < len(pattern):
        if pattern[i].text in ('(', '['):
            if pattern[i].text == '[' and any(t.text == '*' for t in pattern[i:closing(pattern, i)]):
                return None   # a path count is not a row count of a fixed pattern here
            i = closing(pattern, i) + 1
        elif pattern[i].text in PATTERN_PUNCT:
            i += 1
        else:
            return None
    if any(t.kind == 'ident' and t.upper in TOP_CLAUSES - {'WHERE'} | REJECT for t in predicate
           if not _nested(predicate, t)):
        return None
    return pattern, predicate


def _nested(tokens, token):
    """Whether `token` is inside brackets of `tokens` (a nested subquery)."""
    depth = 0
    for t in tokens:
        if t is token:
            return depth > 0
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
    return False


def _named_nodes(pattern):
    """[(name, degree, first position)] of the named node groups."""
    degree, first = {}, {}
    i = 0
    while i < len(pattern):
        if pattern[i].text == '(':
            end = closing(pattern, i)
            if i + 1 < end and pattern[i + 1].kind == 'ident':
                name = pattern[i + 1].text
                d = (i > 0 and pattern[i - 1].text in ('-', '->', '<-')) + \
                    (end + 1 < len(pattern) and pattern[end + 1].text in ('-', '->', '<-'))
                degree[name] = degree.get(name, 0) + d
                first.setdefault(name, i)
            i = end + 1
        elif pattern[i].text == '[':
            i = closing(pattern, i) + 1
        else:
            i += 1
    return [(n, degree[n], first[n]) for n in degree]


def _bound(tokens):
    """Names a statement binds: pattern variables, AS aliases."""
    names = set()
    for i, t in enumerate(tokens):
        if t.text in ('(', '[') and i + 2 < len(tokens) and tokens[i + 1].kind == 'ident' \
                and tokens[i + 2].text in (')', ']', ':', '{', '*'):
            names.add(tokens[i + 1].text)
        if t.kind == 'ident' and t.upper == 'AS' and i + 1 < len(tokens) and tokens[i + 1].kind == 'ident':
            names.add(tokens[i + 1].text)
    return names


def _references(tokens):
    """Identifiers used as variables (not properties, labels or functions)."""
    out = set()
    for i, t in enumerate(tokens):
        if t.kind != 'ident' or (i and tokens[i - 1].text in ('.', ':', '|')):
            continue
        if i + 1 < len(tokens) and tokens[i + 1].text in ('(', '{'):
            continue
        out.add(t.text)
    return out


def _top_clauses(tokens):
    """[(index, keyword)] of depth-0 clause keywords."""
    out, depth = [], 0
    for i, t in enumerate(tokens):
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        elif depth == 0 and t.kind == 'ident' and t.upper in TOP_CLAUSES | REJECT:
            if t.upper == 'MATCH' and i and tokens[i - 1].upper == 'OPTIONAL':
                continue
            out.append((i, t.upper))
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
    return [x for x in out if x]


def _aggregate(tokens):
    return any(t.kind == 'ident' and t.upper in AGGREGATES and i + 1 < len(tokens) and tokens[i + 1].text == '('
               and not (i and tokens[i - 1].text == '.') for i, t in enumerate(tokens))


def _groups(pattern):
    """Node and relationship groups of a pattern list:
    [('node'|'rel', start, end, variable, [label token indexes], direction)]."""
    out, i = [], 0
    while i < len(pattern):
        if pattern[i].text in ('(', '['):
            end = closing(pattern, i)
            kind = 'node' if pattern[i].text == '(' else 'rel'
            inner = pattern[i + 1:end]
            var = inner[0].text if inner and inner[0].kind == 'ident' else None
            labels = [i + 1 + k for k, t in enumerate(inner)
                      if t.kind in ('ident', 'quoted') and k and inner[k - 1].text in (':', '|')]
            if any(t.text in ('{', '*') for t in inner):
                labels = None
            direction = None
            if kind == 'rel':
                before = pattern[i - 1].text if i else ''
                after = pattern[end + 1].text if end + 1 < len(pattern) else ''
                direction = '->' if after == '->' else '<-' if before == '<-' else '-'
            out.append((kind, i, end, var, labels, direction))
            i = end + 1
        else:
            i += 1
    return out


def _assignment_valid(pattern, groups, choice, schema):
    """Each relationship's type connects the labels of its endpoints."""
    label_of = {}
    for k, (kind, start, end, var, labels, _) in enumerate(groups):
        if kind == 'node' and labels:
            label = choice.get(labels[0], pattern[labels[0]].text)
            if var is not None:
                if label_of.get(var, label) != label:
                    return False
                label_of[var] = label
    nodes = [(k, g) for k, g in enumerate(groups) if g[0] == 'node']
    for k, (kind, start, end, var, labels, direction) in enumerate(groups):
        if kind != 'rel':
            continue
        left = next((g for j, g in reversed(nodes) if j < k), None)
        right = next((g for j, g in nodes if j > k), None)
        if left is None or right is None:
            return False
        ends = []
        for g in (left, right):
            if g[4]:
                ends.append(choice.get(g[4][0], pattern[g[4][0]].text))
            elif g[3] in label_of:
                ends.append(label_of[g[3]])
            else:
                return False
        rel_type = choice.get(labels[0], pattern[labels[0]].text)
        _, item = schema.table(rel_type)
        if item is None:
            return False
        pairs = {(r['source_vertex'].upper(), r['destination_vertex'].upper())
                 for r in item.get('vertex_type_pair_relations') or []}
        src, dst = (ends[1], ends[0]) if direction == '<-' else (ends[0], ends[1])
        if direction == '-':
            if (src.upper(), dst.upper()) not in pairs and (dst.upper(), src.upper()) not in pairs:
                return False
        elif (src.upper(), dst.upper()) not in pairs:
            return False
    return True


def _merge_arms(bodies, schema):
    """One union-label body whose row count is the sum of the arms' counts,
    or None.  The arms are equal but for single labels/types of their
    pattern; the union pattern's rows are partitioned by the label and type
    each row takes at every position, so its count is the sum of the counts
    of the schema-valid assignments, which must be exactly the arms."""
    split = [_split_body(b) for b in bodies]
    if any(x is None for x in split):
        return None
    patterns = [p for p, _ in split]
    predicates = [render(q) for _, q in split]
    if len(set(predicates)) != 1 or len({len(p) for p in patterns}) != 1:
        return None
    first = patterns[0]
    groups = _groups(first)
    if any(g[4] is None or len(g[4]) > 1 for g in groups):
        return None
    slots = {g[4][0] for g in groups if g[4]}
    differing = []
    for i in range(len(first)):
        texts = [p[i].text for p in patterns]
        if len(set(texts)) == 1:
            continue
        if i not in slots:
            return None
        differing.append(i)
    if not differing:
        return None
    arms = {tuple(p[i].text for i in differing) for p in patterns}
    if len(arms) != len(patterns):
        return None
    options = [sorted({p[i].text for p in patterns}) for i in differing]
    from itertools import product
    total = 1
    for o in options:
        total *= len(o)
    if total > 4096:
        return None
    valid = {combo for combo in product(*options)
             if _assignment_valid(first, groups, dict(zip(differing, combo)), schema)}
    if valid != arms:
        return None
    merged = list(first)
    for i, option in sorted(zip(differing, options), reverse=True):
        is_rel = any(g[0] == 'rel' and g[4] and g[4][0] == i for g in groups)
        text = ('|:' if is_rel else ':').join(option)
        new = tokenize(text)
        new[0].ws = merged[i].ws
        merged[i:i + 1] = new
    out = tokenize('MATCH') + merged
    if split[0][1]:
        out += tokenize(' WHERE') + split[0][1]
    return out


def merge_label_arms(tokens, schema):
    """`count{A1} + ... + count{An}` (depth 0, adjacent) as one count{U}."""
    if schema is None:
        return tokens
    found = _regions(tokens)
    chains, chain = [], []
    for region in found:
        lo, hi, body, exists = region
        if not exists and chain and chain[-1][1] + 1 == lo and tokens[lo - 1].text == '+':
            chain.append(region)
            continue
        if len(chain) > 1:
            chains.append(chain)
        chain = [] if exists else [region]
    if len(chain) > 1:
        chains.append(chain)
    for chain in reversed(chains):
        # arms equal up to pattern labels/types form one class each
        classes = {}
        for region in chain:
            parts = _split_body(region[2])
            if parts is None:
                classes = None
                break
            pattern, predicate = parts
            groups = _groups(pattern)
            if any(g[4] is None for g in groups):
                classes = None
                break
            slots = {i for g in groups for i in g[4]}
            key = (tuple('\0' if i in slots else t.text for i, t in enumerate(pattern)), render(predicate))
            classes.setdefault(key, []).append(region)
        if not classes or len(classes) == len(chain):
            continue
        pieces = []
        for members in classes.values():
            if len(members) == 1:
                pieces.append(tokens[members[0][0]:members[0][1]])
                continue
            merged = _merge_arms([body for _, _, body, _ in members], schema)
            if merged is None:
                pieces = None
                break
            pieces.append(tokenize('count {') + merged + tokenize(' }'))
        if pieces is None:
            continue
        lo, hi = chain[0][0], chain[-1][1]
        new = []
        for k, piece in enumerate(pieces):
            if k:
                new += tokenize(' +')
            piece = list(piece)
            piece[0] = type(piece[0])(piece[0].kind, piece[0].text, ' ')
            new += piece
        tokens[lo:hi] = new
    return tokens


def hoist(text, schema=None):
    """The statement with its uncorrelated count subqueries as leading
    stages (adjacent label-variant count arms merged first), or None."""
    tokens = merge_label_arms(tokenize(text.strip().rstrip(';')), schema)
    clauses = _top_clauses(tokens)
    if not clauses or any(word in REJECT for _, word in clauses):
        return None
    found = _regions(tokens)
    if not found:
        return None
    outside = list(tokens)
    for lo, hi, _, _ in reversed(found):
        del outside[lo:hi]
    outer = _bound(outside)
    hoisted = []
    for lo, hi, body, exists in found:
        parts = _split_body(body)
        if parts is None or _references(body) & outer:
            continue
        hoisted.append((lo, hi, parts, exists))
    if not hoisted:
        return None
    if any(t.kind == 'ident' and t.text.startswith('cico_h') for t in tokens):
        return None
    # The clause using the last hoisted region; every WITH before it carries.
    ends = [i for i, _ in clauses]
    def clause_of(position):
        k = max(k for k, i in enumerate(ends) if i <= position)
        return k
    last = max(clause_of(lo) for lo, *_ in hoisted)
    users = {clause_of(lo) for lo, *_ in hoisted}
    names = [f'cico_h{k}' for k in range(len(hoisted))]
    carry = ', '.join(names)
    inserts = []
    for k, (position, word) in enumerate(clauses[:last + 1]):
        end = ends[k + 1] if k + 1 < len(ends) else len(tokens)
        if word in ('WITH', 'RETURN') and k in users and _aggregate(tokens[position + 1:end]):
            return None   # a constant next to an aggregate: implicit grouping
        if word != 'WITH' or k == last:
            continue
        items = tokens[position + 1:end]
        start = position + 1
        if items and items[0].upper == 'DISTINCT':
            start += 1
            items = items[1:]
        if _aggregate(items) and not any(not _aggregate(x) for x in _items(items) if x[0].text != '*'):
            return None   # a global aggregate would become grouped
        if items and items[0].text == '*':
            inserts.append((start + 1, ', ' + carry))
        else:
            inserts.append((start, carry + ','))
    edits = [(lo, hi, (f'({name} > 0)' if exists else name))
             for (lo, hi, _, exists), name in zip(hoisted, names)]
    edits += [(at, at, text) for at, text in inserts]
    for lo, hi, new in sorted(edits, key=lambda e: (e[0], e[1]), reverse=True):
        replacement = tokenize(new)
        replacement[0].ws = ' '
        tokens[lo:hi] = replacement
    stages = []
    for k, ((_, _, (pattern, predicate), _), name) in enumerate(zip(hoisted, names)):
        pattern = list(pattern)
        nodes = _named_nodes(pattern)
        if nodes:
            witness = max(nodes, key=lambda x: (x[1], -x[2]))[0]
        else:
            witness = f'cico_hw{k}'
            pattern[1:1] = tokenize(witness + ' ')
        stage = ('OPTIONAL MATCH ' if k else 'MATCH ') + render(pattern)
        if predicate:
            stage += ' WHERE ' + render(predicate)
        stage += ' WITH ' + ', '.join(names[:k] + [f'count({witness}) AS {name}'])
        stages.append(stage)
    return ' '.join(stages) + ' ' + render(tokens)
