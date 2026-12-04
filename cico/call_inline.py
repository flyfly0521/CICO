"""Lower cardinalities of two scoped OPTIONAL set comprehensions.

A prefix of named node-only patterns has one row per tuple of node identities.
Each scoped CALL also returns exactly one row per input: the set of non-null
keys in its OPTIONAL arm. Grouping by the full prefix tuple preserves that
multiplicity, and a single-table primary key identifies its node bijectively.
The intersection is the conjunction of the two independent arms with their
key nodes unified. The arms may reuse an edge (including on the diagonal):
their original CALL scopes are independent, so the combined pattern is
introduced after Neo4j relationship uniqueness has been made explicit.
Empty sets still produce zero, since OPTIONAL preserves the prefix row and
count(DISTINCT node) ignores its null extension.
"""
from .neo4j import Tok, render, tokenize
from .queryparts import _top_level
from .syntax import closing, name, split_top


def _words(tokens):
    return [t.upper if t.kind == 'ident' else t.text for t in tokens]


def _identifier(token):
    return token.kind in ('ident', 'quoted')


def _node(pattern):
    if len(pattern) >= 3 and pattern[0].text == '(' and closing(pattern, 0) == len(pattern) - 1 \
            and pattern[1].kind == 'ident':
        return pattern[1].text
    return None


def _arm(tokens, scope):
    # CALL (import) { OPTIONAL MATCH (import)-[edge:type]->(value:label)
    #                 [WHERE comparisons] RETURN collect(DISTINCT value.key) AS alias }
    if len(tokens) < 7 or tokens[1].text != '(' or tokens[3].text != ')' \
            or tokens[2].text not in scope or tokens[4].text != '{' \
            or closing(tokens, 4) != len(tokens) - 1:
        return None
    body = tokens[5:-1]
    clauses = _top_level(body)
    if [word for _, word in clauses] != ['OPTIONAL', 'RETURN'] \
            or clauses[0][0] != 0 or _words(body[:2]) != ['OPTIONAL', 'MATCH']:
        return None
    ret = body[clauses[-1][0] + 1:]
    pattern = body[2:17]
    if len(pattern) != 15 or _words(pattern[:5]) != ['(', tokens[2].upper, ')', '-', '['] \
            or [pattern[i].text for i in (6, 8, 9, 10, 12, 14)] != [':', ']', '->', '(', ':', ')'] \
            or pattern[1].text != tokens[2].text \
            or any(pattern[i].kind != 'ident' for i in (5, 11)) \
            or not all(_identifier(pattern[i]) for i in (7, 13)):
        return None
    edge, value, label = (pattern[i].text for i in (5, 11, 13))
    if len(ret) != 9 or _words(ret[:3]) != ['COLLECT', '(', 'DISTINCT'] \
            or [t.text for t in ret[3:5]] != [value, '.'] or _words(ret[6:8]) != [')', 'AS'] \
            or not _identifier(ret[5]) or ret[8].kind != 'ident':
        return None
    between = body[17:clauses[-1][0]]
    if between and (between[0].upper != 'WHERE' or len(between) == 1):
        return None
    predicate = between[1:]
    # Only deterministic comparisons of literals, parameters and arm properties.
    conjuncts = [Tok(t.kind, t.upper, t.ws) if t.kind == 'ident' and t.upper == 'AND' else t
                 for t in predicate]
    for condition in split_top(conjuncts, 'AND') if predicate else []:
        operators = [i for i, t in enumerate(condition) if t.text in ('<', '<=', '=', '>=', '>', '<>')]
        if len(operators) != 1:
            return None
        i = operators[0]
        for operand in (condition[:i], condition[i + 1:]):
            if len(operand) == 1 and operand[0].kind in ('param', 'number', 'string'):
                continue
            if len(operand) != 3 or operand[0].text not in (tokens[2].text, edge, value) \
                    or operand[1].text != '.' or not _identifier(operand[2]):
                return None
    return pattern, predicate, edge, value, label, ret[5], ret[8].text


def inline_collection_counts(tokens, frontend):
    if not any(t.kind == 'ident' and t.upper == 'CALL' for t in tokens):
        return tokens
    clauses = _top_level(tokens)
    if [word for _, word in clauses[:6]] != ['MATCH', 'CALL', 'CALL', 'WITH', 'WITH', 'RETURN'] \
            or clauses[0][0] != 0:
        return tokens
    _, first, second, combine, size, tail = [i for i, _ in clauses[:6]]
    scope = [_node(pattern) for pattern in split_top(tokens[1:first])]
    if None in scope or len(set(scope)) != len(scope):
        return tokens
    arms = [_arm(tokens[first:second], scope), _arm(tokens[second:combine], scope)]
    if None in arms:
        return tokens
    p1, c1, e1, v1, l1, k1, a1 = arms[0]
    p2, c2, e2, v2, l2, k2, a2 = arms[1]
    bound = set(scope) | {e1, e2, v1, v2, a1, a2}
    if len(bound) != len(scope) + 6 or l1 != l2 or name(k1) != name(k2):
        return tokens
    label = name(p1[13])
    tables = frontend.labels.get(label, [label])
    if label in frontend.typed or len(tables) != 1:
        return tokens
    table = tables[0].upper()
    key = frontend.prop_names.get(table, {}).get(name(k1), name(k1))
    if frontend.primary_keys.get(table) != [key]:
        return tokens
    items = split_top(tokens[combine + 1:size])
    if len(items) != 3 or {render(item) for item in items[:2]} != {a1, a2}:
        return tokens
    item = items[2]
    if len(item) != 11 or _words(item)[2:3] != ['IN'] or _words(item)[4:5] != ['WHERE'] \
            or _words(item)[6:7] != ['IN'] or _words(item)[9:10] != ['AS'] \
            or item[1].kind != 'ident' or item[10].kind != 'ident' \
            or [item[i].text for i in (0, 3, 5, 7, 8)] != ['[', a1, item[1].text, a2, ']'] \
            or item[10].text in bound:
        return tokens
    inter = item[10].text
    removed = {a1, a2, inter}
    # The next WITH consumes the lists exclusively via size() and explicitly
    # names its outputs. They are then out of scope.
    consumer = []
    used = set()
    for output in split_top(tokens[size + 1:tail]):
        if len(output) < 3 or _words(output[-2:-1]) != ['AS'] or not _identifier(output[-1]):
            return tokens
        i = 0
        while i < len(output) - 2:
            t = output[i]
            if i + 3 < len(output) and _words(output[i:i + 2]) == ['SIZE', '('] \
                    and output[i + 2].text in removed and output[i + 3].text == ')':
                used.add(output[i + 2].text)
                consumer.append(t.ws + output[i + 2].text)
                i += 4
                continue
            if t.kind != 'number' and t.text not in ('+', '-', '*', '/', '%', '(', ')'):
                return tokens
            consumer.append(t.ws + t.text)
            i += 1
        consumer.extend((' AS ', output[-1].text, ', '))
    if used != removed:
        return tokens

    def where(predicate):
        return ' WHERE ' + render(predicate) if predicate else ''

    def stage(pattern, predicate, grouping, value, alias):
        return (f' OPTIONAL MATCH {pattern}{where(predicate)}'
                f' WITH {", ".join(grouping)}, count(DISTINCT {value}) AS {alias}')

    def join_value(parts):
        # Rename only property owners, leaving identically named properties alone.
        return ''.join(t.ws + (v1 if t.text == v2 and i + 1 < len(parts)
                               and parts[i + 1].text == '.' and (i == 0 or parts[i - 1].text != '.')
                               else t.text) for i, t in enumerate(parts)).strip()

    filters = [f'({p})' for p in (render(c1), join_value(c2)) if p]
    join = f'{render(p1)}, {render(p2[:10])}({v1})'
    result = (render(tokens[:first])
              + stage(render(p1), c1, scope, v1, a1)
              + stage(render(p2), c2, scope + [a1], v2, a2)
              + stage(join, tokenize(' AND '.join(filters)), scope + [a1, a2], v1, inter)
              + ' WITH ' + ''.join(consumer[:-1]) + ' ' + render(tokens[tail:]))
    return tokenize(result)
