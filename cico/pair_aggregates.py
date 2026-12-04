"""Grouped undirected edge scans answered by ordered-pair FILLs.

FILL groups by the stored edge's endpoint keys. Ordered uniqueness ensures
that each stored aggregate accounts for one physical edge's witnesses.
The query keeps the undirected scan and its original grouping: summing the
per-edge counts/sums (or aggregating extrema) preserves the multiplicity of
each orientation, even if both directed edges between two nodes exist.

A symmetric witness graph must be isomorphic under an endpoint swap and
its aggregate operand must be invariant under that isomorphism. An
undirected witness can instead be partitioned by its stored direction;
two FILLs must account for the resulting disjoint sets of rows. Mandatory
matches use a positive row count as a group-presence test. Optional
owner lookups can use a sum FILL when the original sums zero for every
missing witness/owner and the carrier's default is zero.
"""
from dataclasses import dataclass
from itertools import permutations
import re

from .engine import EngineError
from .errors import Unsupported
from .neo4j import _q, tokenize
from .printer import Printer, children_of
from .rel_projections import _edge, _literal_is_exact, _parts, _plain
from .statements import parse_fill


@dataclass
class Pattern:
    nodes: dict
    edges: dict
    filters: list


def _pattern(clauses, exclude=None):
    nodes, edges, filters = {}, {}, []
    for clause in clauses:
        if clause['kind'] != 'MATCH' or clause.get('has_hint'):
            return None
        for graph in clause['graphs']:
            for node in graph['nodes']:
                uid = node['uid']
                tables = set(node['tables'])
                nodes[uid] = nodes.get(uid, tables) & tables
            for edge in graph['rels']:
                if edge['uid'] == exclude:
                    continue
                if edge['uid'] in edges or edge['src'] == edge['dst']:
                    return None
                edges[edge['uid']] = edge
        filters.extend(_conjuncts(clause.get('predicate')))
    if len(nodes) > 6 or len(edges) > 5 or not all(nodes.values()):
        return None
    return Pattern(nodes, edges, filters)


def _conjuncts(expr):
    if not expr:
        return []
    if expr['k'] == 'AND':
        return [term for child in expr['children'] for term in _conjuncts(child)]
    return [expr]


def _relation_pairs(mw):
    out = {}
    for table in mw.schema.edges:
        name = table['type_name']
        pairs = {(p['source_vertex'], p['destination_vertex']) for p in table['vertex_type_pair_relations']}
        out[name] = pairs
        out.update({f'{name}_{a}_{b}': {(a, b)} for a, b in pairs})
    return out


def _compatible(rel, nodes, pairs):
    src, dst = nodes[rel['src']], nodes[rel['dst']]
    for table in rel['tables']:
        for a, b in pairs[table]:
            if a in src and b in dst:
                yield table, a, b
            if rel['direction'] == 'BOTH' and b in src and a in dst:
                yield table, b, a


def _domains(pattern, pairs):
    # A table excluded by a mandatory relationship's schema cannot produce a
    # witness. Iterate to propagate these restrictions along the whole arm.
    nodes = dict(pattern.nodes)
    while True:
        before = dict(nodes)
        for rel in pattern.edges.values():
            if rel.get('recursive'):
                continue
            valid = list(_compatible(rel, nodes, pairs))
            nodes[rel['src']] = nodes[rel['src']] & {a for _, a, _ in valid}
            nodes[rel['dst']] = nodes[rel['dst']] & {b for _, _, b in valid}
        if nodes == before:
            return nodes


def _edge_key(rel, mapping, nodes, pairs):
    src, dst = mapping[rel['src']], mapping[rel['dst']]
    direction = rel['direction']
    if direction == 'BOTH':
        src, dst = sorted((src, dst))
    rec = rel.get('recursive')
    bounds = None
    if rec:
        if rel['rel_type'] != 1 or rec.get('semantic') != 0 or any(
                rec.get(k) for k in ('weighted', 'node_predicate', 'rel_predicate', 'unsupported')):
            raise Unsupported('unsupported recursive pair witness')
        bounds = rec['lower'], rec['upper'], frozenset(rec['inner_node']['tables'])
    tables = rel['tables'] if rec else (t for t, _, _ in _compatible(rel, nodes, pairs))
    return src, dst, direction, bounds, frozenset(tables)


def _maps(source, target, source_ends, target_ends, pairs):
    """Isomorphisms of small bound witness graphs, fixing the interface."""
    if len(source.nodes) != len(target.nodes) or len(source.edges) != len(target.edges):
        return
    left, right = _domains(source, pairs), _domains(target, pairs)
    if not all(left.values()) or not all(right.values()):
        return
    fixed = dict(zip(source_ends, target_ends))
    interior = sorted(set(left) - set(source_ends))
    target_interior = sorted(set(right) - set(target_ends))
    identity = {uid: uid for uid in right}
    target_edges = {uid: _edge_key(e, identity, right, pairs) for uid, e in target.edges.items()}
    for assigned in permutations(target_interior):
        nodes = {**fixed, **dict(zip(interior, assigned))}
        if len(nodes) != len(left) or len(set(nodes.values())) != len(right) or any(
                left[a] != right[b] for a, b in nodes.items()):
            continue
        edge_keys = {uid: _edge_key(e, nodes, left, pairs) for uid, e in source.edges.items()}
        for order in permutations(target_edges):
            edges = dict(zip(edge_keys, order))
            if all(edge_keys[a] == target_edges[b] for a, b in edges.items()):
                yield {**nodes, **edges}


def _entity(expr):
    if expr.get('property') == '_ID':
        return expr.get('owner')
    return expr.get('entity')


def _literal(expr):
    return expr.get('value', {}).get('text') if expr['k'] == 'LITERAL' else None


def _test(expr):
    # The binder represents simple CASE <predicate> WHEN true as = true.
    args = expr.get('children', [])
    if expr['k'] == 'EQUALS' and len(args) == 2:
        a, b = args
        if b['type'] == 'BOOL' and _literal(b) == 'True':
            return a
        if a['type'] == 'BOOL' and _literal(a) == 'True':
            return b
    return expr


def _number(expr):
    while expr.get('function') == 'CAST' and expr['children']:
        expr = expr['children'][0]
    try:
        return float(_literal(expr))
    except (TypeError, ValueError):
        return None


def _term(expr, mapping):
    kind = expr['k']
    if kind == 'PROPERTY':
        return 'property', mapping[expr['owner']], expr['property'], expr['type']
    if kind == 'LITERAL' and _literal_is_exact(expr):
        value = expr['value']
        return 'literal', expr['type'], value.get('null'), expr.get('literal_bits', value.get('text'))
    if kind == 'CASE_ELSE':
        return ('case', tuple((_term(_test(a['when']), mapping), _term(a['then'], mapping))
                              for a in expr['alternatives']), _term(expr['else'], mapping))
    function = expr.get('function', kind)
    if function not in {'AND', 'OR', 'EQUALS', 'NOT_EQUALS', 'LESS_THAN', 'LESS_THAN_EQUALS',
                        'GREATER_THAN', 'GREATER_THAN_EQUALS', 'LABEL', 'TIMESTAMP',
                        'DATE', '+', '-', '*', 'ABS', 'CAST'}:
        raise Unsupported('non-deterministic or unsupported pair witness expression')
    args = expr['children']
    if function == 'LABEL':
        # The second argument is a binder lookup table for the node labels.
        args = args[:1]
    terms = tuple(_term(arg, mapping) for arg in args)
    if function in ('AND', 'OR', 'EQUALS', 'NOT_EQUALS'):
        terms = tuple(sorted(terms, key=repr))
    return function, expr['type'], terms


def _integer_gap(expr, mapping):
    """ABS(x-y) and the equivalent DOUBLE CASE for two INT32 properties.

    Neo4j evaluates integer differences in INT64. Every INT32 value and
    every possible INT32 difference has an exact DOUBLE representation.
    """
    args = expr['children']
    if expr.get('function') == 'ABS' and len(args) == 1 and args[0].get('function') == '-':
        operands = args[0]['children']
    elif expr['k'] == 'CASE_ELSE' and len(expr['alternatives']) == 1:
        item = expr['alternatives'][0]
        test, yes, no = item['when'], item['then'], expr['else']
        if test['k'] != 'GREATER_THAN_EQUALS' or not no or any(
                e.get('function') != '-' or e['type'] != 'DOUBLE' for e in (yes, no)):
            return None
        x, y = test['children']
        if any(e.get('function') != 'CAST' or e['type'] != 'DOUBLE' for e in (x, y)):
            return None
        xy = [_term(e, mapping) for e in (x, y)]
        if [_term(e, mapping) for e in yes['children']] != xy or \
                [_term(e, mapping) for e in no['children']] != xy[::-1]:
            return None
        operands = [x['children'][0], y['children'][0]]
    else:
        return None
    if len(operands) != 2 or any(e['k'] != 'PROPERTY' or e['type'] != 'INT32' for e in operands):
        return None
    return 'integer_gap', tuple(sorted((_term(e, mapping) for e in operands), key=repr))


def _stat(expr, mapping, owner=None):
    if expr['k'] != 'AGGREGATE_FUNCTION' or expr.get('distinct'):
        return None
    function = expr['function']
    args = expr['children']
    if function == 'COUNT_STAR' or function == 'COUNT' and (
            not args or len(args) == 1 and _entity(args[0]) in mapping):
        return ('COUNT',)
    if function not in ('MIN', 'MAX', 'SUM') or len(args) != 1:
        return None
    arg = args[0]
    if owner is not None:
        if function != 'SUM' or arg['k'] != 'CASE_ELSE' or len(arg['alternatives']) != 1 \
                or _number(arg['else']) != 0:
            return None
        item = arg['alternatives'][0]
        test = _test(item['when'])
        if test['k'] != 'IS_NOT_NULL' or _entity(test['children'][0]) != owner:
            return None
        arg = item['then']
    gap = _integer_gap(arg, mapping) if function in ('MIN', 'MAX') else None
    return function, gap or _term(arg, mapping)


def _owners(expr, ignored=()):
    if expr['uid'] in ignored:
        return set()
    if expr.get('unsupported') or 'subquery' in expr or expr['k'] == 'PATH':
        raise Unsupported('unsupported expression in pair projection')
    owner = expr.get('owner') or expr.get('entity')
    return ({owner} if owner else set()).union(*(_owners(child, ignored) for child in children_of(expr)))


def _grouping(projection, endpoints):
    group = projection['group_by']
    return len(group) == 2 and {_entity(g) for g in group} == set(endpoints)


def _relation(mw, edge):
    dialect = mw.profile.dialect
    groups = {dialect.rel_group.get(t, t).upper() for t in edge['tables']}
    if len(groups) != 1:
        return None
    group = groups.pop()
    return dialect.rel_names.get(group, group)


def _constraint(mw, kind, rel):
    return next((c for c in mw.constraints.items if c.kind == kind and c.rel.upper() == rel.upper()), None)


def _query_filters(mw, pattern, base, ends):
    """Keep residual filters, discharging only schema/constraint implications."""
    premises = set()
    filters = []
    for expr in pattern.filters:
        a, b = expr.get('children', [None, None]) if expr['k'] in ('EQUALS', 'NOT_EQUALS') else (None, None)
        if expr['k'] == 'NOT_EQUALS':
            left, right = (pattern.edges.get(_entity(x)) for x in (a, b))
            nonloop = _constraint(mw, 'no_self_loop', _relation(mw, base))
            if nonloop and left and right and left['direction'] == right['direction'] == 'SINGLE' and (
                    {left['src'], right['src']} == set(ends) or {left['dst'], right['dst']} == set(ends)):
                premises.add(nonloop.describe())
                continue
        if expr['k'] == 'EQUALS':
            if a['k'] == 'LITERAL':
                a, b = b, a
            if a['k'] == 'PROPERTY' and _literal(b) is not None:
                for edge in pattern.edges.values():
                    if edge['direction'] != 'SINGLE' or edge.get('recursive') or edge['dst'] != a['owner']:
                        continue
                    for item in mw.constraints.items:
                        if item.kind != 'endpoint_labels' or item.rel != _relation(mw, edge):
                            continue
                        typed = mw.frontend.typed.get(item.dst, {})
                        if (typed.get('property'), typed.get('value')) == (a['property'], _literal(b)) and \
                                pattern.nodes[a['owner']] == {typed['table']} and \
                                mw.constraints._covers(item.src, pattern.nodes[edge['src']]):
                            premises.add(item.describe())
                            break
                    else:
                        continue
                    break
                else:
                    filters.append(expr)
                continue
        filters.append(expr)
    return Pattern(pattern.nodes, pattern.edges, filters), premises


def _filters(pattern, mapping):
    return sorted((_term(expr, mapping) for expr in pattern.filters), key=repr)


def _can_match(source, target, ends, target_ends, pairs):
    identity = {uid: uid for uid in (*target.nodes, *target.edges)}
    target_filters = _filters(target, identity)
    for mapping in _maps(source, target, ends, target_ends, pairs):
        if _filters(source, mapping) == target_filters:
            yield mapping


def _orient(pattern, rel, reverse):
    edge = pattern.edges[rel]
    src, dst = edge['src'], edge['dst']
    if reverse:
        src, dst = dst, src
    directed = dict(edge, direction='SINGLE', src=src, dst=dst)
    return Pattern(pattern.nodes, {**pattern.edges, rel: directed}, pattern.filters)


def _owner_symmetry(mw, pattern, initial_arm, lookup, pairs):
    """Prove that the recursive owner arm has the same witnesses per owner
    when its start switches across a relationship of the recursive type."""
    if len(lookup.edges) != 2:
        return None
    rec = next((edge for edge in lookup.edges.values() if edge.get('recursive')), None)
    if not rec:
        return None
    owner_edge = next(edge for edge in lookup.edges.values() if edge is not rec)
    if owner_edge.get('recursive') or rec['direction'] != 'SINGLE' or owner_edge['direction'] != 'SINGLE' \
            or rec['dst'] != owner_edge['dst'] or rec['recursive']['lower'] != 0 \
            or rec['recursive']['upper'] != 4294967295:
        return None
    rel, owner_rel = _relation(mw, rec), _relation(mw, owner_edge)
    start, root, owner = rec['src'], rec['dst'], owner_edge['src']
    if set(initial_arm.nodes) & set(lookup.nodes) != {start} or root == owner or any(
            _owners(e) - {owner} for e in lookup.filters):
        return None
    middle = [edge for edge in initial_arm.edges.values() if edge['direction'] == 'BOTH'
              and not edge.get('recursive') and start in (edge['src'], edge['dst'])
              and set(edge['tables']) == set(rec['tables'])]
    if len(middle) != 1 or not rel or not owner_rel or rel not in mw.frontend.acyclic:
        return None
    # The declared owner set ranges over the whole relationship types.
    group = mw.frontend.rels.get(rel, [rel])
    all_children = {child for table in group for a, b in pairs[table]
                    for child in (table, f'{table}_{a}_{b}')}
    covered = {pair for table in rec['tables'] for pair in pairs[table]}
    if not set(rec['tables']) <= all_children or covered != set().union(*(pairs[t] for t in group)):
        return None
    if len(owner_edge['tables']) != 1 or pairs[owner_edge['tables'][0]] != {
            (a, b) for a in lookup.nodes[owner] for b in lookup.nodes[root]}:
        return None
    owner_types = mw.frontend.rels.get(owner_rel, [owner_rel])
    if sum(len(pairs[t]) for t in owner_types) != 1:
        return None
    # A root table must be terminal. With a functional acyclic successor and
    # at most one incoming ownership edge per root, each owner witness has
    # multiplicity one. The declaration equates those sets of owners.
    if any(a in lookup.nodes[root] for table in rec['tables'] for a, _ in pairs[table]):
        return None
    message_tables = {a for table in rec['tables'] for a, _ in pairs[table]}
    functional = mw.constraints.at_most_one_out(rel, message_tables)
    unique_owner = mw.constraints.at_most_one_in(owner_rel, lookup.nodes[root])
    same = next((c for c in mw.constraints.items if c.kind == 'same_reachable_owner' and c.rel == rel
                 and c.owner_rel == owner_rel and c.root not in mw.constraints.typed
                 and c.owner not in mw.constraints.typed
                 and lookup.nodes[root] == set(mw.constraints.labels.get(c.root, [c.root]))
                 and lookup.nodes[owner] == set(mw.constraints.labels.get(c.owner, [c.owner]))), None)
    if not functional or not unique_owner or not same:
        return None
    # Compare the witness graph without the attachment to one end of the
    # reply. Exact query-to-FILL matching still includes this attachment.
    skeleton = Pattern(pattern.nodes, {k: e for k, e in pattern.edges.items() if k != rec['uid']}, pattern.filters)
    attachment = start, {middle[0]['src'], middle[0]['dst']}
    return owner, skeleton, attachment, {functional.describe(), unique_owner.describe(),
                                        same.describe(), f'acyclic: {rel}'}


@dataclass
class Fill:
    name: str
    ends: tuple
    pattern: Pattern
    columns: list


def _fill(mw, name, fill, table, endpoint_tables):
    try:
        parts = _parts(mw.engine.bind(fill.source, {})['ir'])
    except EngineError:
        return None
    if len(parts) < 2 or any(not _plain(part) for part in parts[:-1]):
        return None
    initial = _edge(parts[0])
    if initial is None or parts[0]['reading'][0].get('predicate'):
        return None
    base, src, dst = initial
    ends = src['uid'], dst['uid']
    if base['tables'] != [table] or (src['tables'], dst['tables']) != endpoint_tables:
        return None
    for part in parts[:-1]:
        if not all(e.get('entity') for e in part['projection']['expressions']):
            return None
    clauses = [clause for part in parts[1:] for clause in part['reading']]
    if any(c.get('optional') for c in clauses) or any(p.get('updating') for p in parts):
        return None
    body = _pattern(clauses)
    last = parts[-1]
    projection = last['projection']
    if not body or not set(ends) <= body.nodes.keys() or last.get('predicate') or any(
            projection.get(key) for key in ('distinct', 'skip', 'limit', 'order_by')):
        return None
    expr = projection['expressions']
    if len(expr) != len(fill.columns) + 2 or len(projection['group_by']) != 2 or \
            {e['uid'] for e in projection['group_by']} != {e['uid'] for e in expr[:2]}:
        return None
    if any(e['k'] != 'PROPERTY' or e['owner'] != uid or
           mw.schema.table(t[0])[1].get('primary_keys') != [e['property']]
           for uid, t, e in zip(ends, endpoint_tables, expr)):
        return None
    properties = mw.schema.properties(table)
    columns = [(col, e) for col, e in zip(fill.columns, expr[2:]) if properties.get(col) == e['type']]
    return Fill(name, ends, body, columns)


def _is_zero_default(mw, table, column):
    default = mw.schema.defaults.get((table.upper(), column))
    return default is not None and bool(re.fullmatch(r'[+-]?0+(?:\.0+)?', default.strip()))


@dataclass
class Plan:
    expressions: dict
    guard: str
    indexes: set


def _statistics(mw, table, fill, mapping, var):
    stats = {}
    for column, expr in fill.columns:
        try:
            key = _stat(expr, mapping)
        except Unsupported:
            continue
        if key is not None:
            stats[key] = (f'{var}.{_q(column)}', expr['type'],
                          _is_zero_default(mw, table, column))
    return stats


def _symmetric(mw, fill, mapping, required, table, var, optional):
    stats = _statistics(mw, table, fill, mapping, var)
    if not optional:
        count = stats.get(('COUNT',))
        if not count or not count[2]:
            return None
    expressions = {}
    for uid, key in required.items():
        if key not in stats:
            return None
        value, value_type, zero_default = stats[key]
        function = key[0]
        if optional and (function != 'SUM' or not zero_default):
            return None
        if function == 'COUNT':
            expressions[uid] = _sum_count(value)
        elif function == 'SUM':
            expressions[uid] = f'sum({value})'
        elif len(key) > 1 and key[1][0] == 'integer_gap':
            if value_type not in ('DOUBLE', 'INT64'):
                return None
            expressions[uid] = f'CAST({function.lower()}({value}) AS INT64)'
        else:
            expressions[uid] = f'{function.lower()}({value})'
    return Plan(expressions, '' if optional else f'{count[0]} > 0', {fill.name})


def _sum_count(value):
    # The count is non-null on every retained row. Spell the zero case
    # explicitly so Neo4j's native sum has the same bound expression.
    return f'CAST(CASE WHEN sum({value}) IS NOT NULL THEN sum({value}) ELSE 0 END AS INT64)'


def _complementary(mw, pattern, ends, required, fills, table, var, pairs):
    if not required or set(required.values()) != {('COUNT',)}:
        return None
    for rel in pattern.edges.values():
        name = _relation(mw, rel)
        if rel['direction'] != 'BOTH' or rel.get('recursive') or not name:
            continue
        no_loop = _constraint(mw, 'no_self_loop', name)
        if not no_loop and name not in mw.frontend.acyclic:
            continue
        matches = []
        for reverse in (False, True):
            directed = _orient(pattern, rel['uid'], reverse)
            match = next(((fill, count[0]) for fill in fills for mapping in
                          _can_match(fill.pattern, directed, fill.ends, ends, pairs)
                          if (count := _statistics(mw, table, fill, mapping, var).get(('COUNT',))) and count[2]), None)
            if match:
                matches.append(match)
        if len(matches) == 2:
            (forward, fv), (reverse, rv) = matches
            total = f'({fv} + {rv})'
            plan = Plan({uid: _sum_count(total) for uid in required}, f'{total} > 0', {forward.name, reverse.name})
            return plan, no_loop.describe() if no_loop else f'acyclic: {name}'
    return None


class _PairPrinter(Printer):
    def __init__(self, expressions, guard):
        super().__init__('neug', explicit_ids=True)
        self.expressions = expressions
        self.guard = guard

    def expr(self, expression):
        if expression is not None and expression['uid'] not in self.alias_of and \
                expression['uid'] in self.expressions:
            return self.expressions[expression['uid']]
        return super().expr(expression)

    def _clause(self, clause):
        text = super()._clause(clause)
        return text + (' WHERE ' + self.guard if self.part_index == 0 and self.guard else '')


def _query_plan(mw, parts, base, definitions, pairs, tokens):
    part = parts[0]
    endpoints = base['src'], base['dst']
    table = base['tables'][0]
    relation = _relation(mw, base)
    unique = _constraint(mw, 'unique_edge', relation) if relation else None
    if not unique:
        return None
    reading = part['reading']
    body = _pattern(reading, base['uid'])
    if not body or not body.edges:
        return None
    endpoint_tables = tuple(sorted(body.nodes[uid]) for uid in endpoints)
    if endpoint_tables[0] != endpoint_tables[1] or len(endpoint_tables[0]) != 1 or \
            len(pairs[table]) != 1 or tuple(ends[0] for ends in endpoint_tables) not in pairs[table]:
        return None
    projection = part['projection']
    aggregates = projection['aggregates']
    if not aggregates or not _grouping(projection, endpoints) or any(not n for n in projection['names']):
        return None
    aggregate_ids = {e['uid'] for e in aggregates}
    if any(_owners(expr, aggregate_ids) - set(endpoints) for expr in projection['expressions']):
        return None
    body, premises = _query_filters(mw, body, base, endpoints)
    premises.add(unique.describe())
    optional = len(reading) > 1
    owner = None
    attachment = None
    skeleton = body
    if optional:
        if len(reading) != 3 or not all(c.get('optional') for c in reading[1:]) or \
                len(reading[0]['graphs']) != 1 or len(reading[0]['graphs'][0]['rels']) != 1 or \
                reading[0].get('predicate'):
            return None
        owner_arm = _pattern(reading[2:])
        initial_arm = _pattern(reading[1:2])
        if not initial_arm or not owner_arm:
            return None
        proved = _owner_symmetry(mw, body, initial_arm, owner_arm, pairs)
        if not proved:
            return None
        owner, skeleton, attachment, used = proved
        if attachment[0] in endpoints:
            return None
        premises.update(used)

    identity = {uid: uid for uid in (*body.nodes, *body.edges)}
    required = {expr['uid']: _stat(expr, identity, owner) for expr in aggregates}
    if any(key is None for key in required.values()):
        return None
    if optional and any(_owners(expr['children'][0]['alternatives'][0]['then']) - set(initial_arm.nodes)
                        for expr in aggregates):
        return None
    symmetries = _can_match(skeleton, skeleton, endpoints, endpoints[::-1], pairs)
    if not any((not attachment or mapping[attachment[0]] in attachment[1])
               and all(_stat(expr, mapping, owner) == required[expr['uid']] for expr in aggregates)
               for mapping in symmetries):
        return None
    fills = [proved for name, fill in definitions if fill.table.upper() == table.upper()
             and (proved := _fill(mw, name, fill, table, endpoint_tables))]
    if not fills:
        return None
    taken = {t.text.strip('`') for t in tokens}
    var = 'cico_pair'
    while var in taken:
        var += '_'
    for fill in fills:
        for mapping in _can_match(fill.pattern, body, fill.ends, endpoints, pairs):
            plan = _symmetric(mw, fill, mapping, required, table, var, optional)
            if plan:
                return plan, premises, var
    if not optional:
        oriented = _complementary(mw, body, endpoints, required, fills, table, var, pairs)
        if oriented:
            plan, used = oriented
            return plan, premises | {used}, var
    return None


def rewrite(mw, internal, types):
    if not mw.profile.enabled('pair_aggregates') or getattr(mw, '_isolating', False):
        return None
    # Cheap prefilter before binding the query and any of its FILL sources.
    tokens = tokenize(internal)
    if not tokens or tokens[0].upper != 'MATCH' or not any(t.upper in ('COUNT', 'MIN', 'MAX', 'SUM') for t in tokens):
        return None
    names = {t.text.strip('`').upper() for t in tokens if t.kind in ('ident', 'quoted')}
    definitions = [(name, fill) for name, statements in mw.fills.items() for text in statements
                   if (fill := parse_fill(text)) and fill.columns and fill.table.upper() in names
                   and mw.schema.table(fill.table)[0] == 'REL']
    if not definitions:
        return None
    try:
        request = mw.engine.bind(internal, types)
        ir = request['ir']
        parts = _parts(ir)
        if not parts:
            return None
        part = parts[0]
        projection = part.get('projection')
        if not projection or part['updating'] or part.get('predicate') or any(
                projection.get(key) for key in ('distinct', 'skip', 'limit', 'order_by')):
            return None
        reading = part['reading']
        if not reading or reading[0].get('optional') or len(reading[0].get('graphs', [])) != 1:
            return None
        pairs = _relation_pairs(mw)
        graph = reading[0]['graphs'][0]
        for base in graph['rels']:
            if base['direction'] != 'BOTH' or base.get('recursive') or len(base['tables']) != 1:
                continue
            result = _query_plan(mw, parts, base, definitions, pairs, tokens)
            if not result:
                continue
            plan, premises, var = result
            # Preserve the projections and their aliases. Only the carrier
            # reading survives, with the proven per-row aggregate replacements.
            kept = {base['src'], base['dst']}
            bound_nodes = [node for node in graph['nodes'] if node['uid'] in kept]
            part['reading'] = [dict(reading[0], predicate=None,
                                    graphs=[dict(nodes=bound_nodes, rels=[dict(base, raw=var)])])]
            text = _PairPrinter(plan.expressions, plan.guard).print(ir, output_columns=request['columns']).cypher
            selected = mw.engine.bind(text, types)
            if selected['columns'] != request['columns']:
                return None
            return selected['ir'], sorted(plan.indexes), sorted(premises)
    except (EngineError, Unsupported, ValueError, KeyError, IndexError, TypeError):
        return None
    return None
