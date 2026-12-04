"""Factor global aggregates over a cross product of independent arms.

    MATCH (src)-[e1]->(mid {id: $id})-[e2]->(dst) WHERE p1(e1) AND p2(e2)
    RETURN count(src), sum(e1.amount), sum(e2.amount)

The MATCH is a product: removing the anchor `mid` leaves arms that share no
variable, and every conjunct reads at most one arm (plus the anchor), so the
rows of one anchor are R1(mid) x R2(mid).  A global COUNT / SUM over the
product is a sum over anchors of per-arm aggregates times the other arms'
row counts:

    count(*)  = sum_mid  c1 * c2
    sum(f1)   = sum_mid  s1 * c2          (s1 = sum of f1 over R1(mid))

The factored statement aggregates each arm in its own stage, grouped by the
anchor (one stage per arm), and combines the stages at the end:

    MATCH (src)-[e1]->(mid) WHERE ... WITH mid, count(e1) AS c1, sum(e1.amount) AS s1
    MATCH (mid)-[e2]->(dst) WHERE ... WITH mid, c1, s1, count(e2) AS c2, sum(e2.amount) AS s2
    WITH sum(c1 * c2) AS n, ...

so that a per-anchor aggregate index can replace every arm (one index per
arm), which RewriterV4 cannot do on the product itself.

Relationship uniqueness (Neo4j): a conjunct `ea <> eb` between two
single-relationship arms removes the rows where both arms bind the same
relationship.  Those rows are counted by a diagonal stage, the pattern of
arm a with arm b's variables unified with it (for an incoming and an
outgoing edge of `mid`: a self-loop on `mid`), and subtracted:

    count(*) = sum_mid  ca * cb - d             (d = rows of the diagonal)
    sum(fa)  = sum_mid  sa * cb - sum_diag(fa)

Empty products: a global COUNT of no rows is 0 and a global SUM is NULL;
both are restored from the total row count.

Equivalence holds under homomorphism semantics (the internal language),
which is what the input means once the dialect frontend has stated every
uniqueness requirement as a conjunct.
"""
from .errors import Unsupported
from .printer import Printer, is_entity_ref

PREFIX = 'cico_f'


def _conjuncts(e):
    if e is None:
        return []
    if e.get('k') == 'AND' and len(e.get('children') or []) == 2:
        return _conjuncts(e['children'][0]) + _conjuncts(e['children'][1])
    return [e]


def _entities(e, out=None):
    out = set() if out is None else out
    if isinstance(e, dict):
        if e.get('k') == 'PROPERTY' and e.get('owner'):
            out.add(e['owner'])
        if is_entity_ref(e):
            out.add(e['entity'])
        if 'subquery' in e:
            raise Unsupported('subquery in a factored expression')
        for value in e.values():
            if isinstance(value, (dict, list)):
                _entities(value, out)
    elif isinstance(e, list):
        for value in e:
            _entities(value, out)
    return out


def _aggregates(e, out):
    """Aggregate subexpressions of a projection expression (by uid)."""
    if isinstance(e, dict):
        if e.get('k') == 'AGGREGATE_FUNCTION':
            out.setdefault(e['uid'], e)
            return
        for value in e.values():
            if isinstance(value, (dict, list)):
                _aggregates(value, out)
    elif isinstance(e, list):
        for value in e:
            _aggregates(value, out)


def _rel_operand(e):
    """The relationship uid compared by an identity conjunct operand."""
    if is_entity_ref(e) and e.get('entity_kind') == 'REL':
        return e['entity']
    if e.get('k') == 'PROPERTY' and e.get('property') == '_ID':
        return e.get('owner')
    return None


class _Arm:
    def __init__(self, nodes, rels):
        self.nodes, self.rels = nodes, rels          # uid -> IR
        self.conjuncts, self.aggregates = [], []

    @property
    def uids(self):
        return set(self.nodes) | set(self.rels)


def _arms(nodes, rels, anchor):
    """Components of the query graph without `anchor` (relationships with
    the anchor as an endpoint join the component of their other end)."""
    parent = {uid: uid for uid in nodes if uid != anchor}

    def find(x):
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x
    for rel in rels.values():
        ends = [u for u in (rel['src'], rel['dst']) if u != anchor]
        if not ends:
            return None                              # a self-loop on the anchor
        if len(ends) == 2:
            parent[find(ends[0])] = find(ends[1])
    groups = {}
    for uid in parent:
        groups.setdefault(find(uid), set()).add(uid)
    arms = []
    for members in groups.values():
        arm_rels = {u: r for u, r in rels.items() if r['src'] in members or r['dst'] in members}
        arms.append(_Arm({u: nodes[u] for u in members}, arm_rels))
    return arms


def _plan(part):
    """(anchor uid, arms, anchor conjuncts, inequality, aggregates) or None."""
    reading = part.get('reading') or []
    projection = part.get('projection') or {}
    if len(reading) != 1 or reading[0].get('kind') != 'MATCH' or reading[0].get('optional') \
            or reading[0].get('has_hint') or part.get('updating'):
        return None
    if projection.get('group_by') or projection.get('distinct') or projection.get('order_by') \
            or projection.get('skip') is not None or projection.get('limit') is not None:
        return None
    aggregates = {}
    for e in projection.get('expressions') or []:
        _aggregates(e, aggregates)
    if not aggregates or any(a.get('distinct') or a.get('function') not in ('COUNT', 'COUNT_STAR', 'SUM')
                             or len(a.get('children') or []) > 1 for a in aggregates.values()):
        return None
    # every non-aggregate leaf of the projection must be constant
    for e in projection.get('expressions') or []:
        if _entities(_strip_aggregates(e)):
            return None
    nodes, rels = {}, {}
    for graph in reading[0].get('graphs') or []:
        nodes.update({n['uid']: n for n in graph.get('nodes') or []})
        rels.update({r['uid']: r for r in graph.get('rels') or []})
    conjuncts = _conjuncts(reading[0].get('predicate'))
    best = None
    for anchor in nodes:
        arms = _arms(nodes, rels, anchor)
        if not arms or len(arms) < 2:
            continue
        owner = {}
        for index, arm in enumerate(arms):
            for uid in arm.uids:
                owner[uid] = index
        anchor_conjuncts, inequalities, ok = [], [], True
        for c in conjuncts:
            touched = {owner[u] for u in _entities(c) if u in owner}
            if not (_entities(c) - set(owner) - {anchor}) and len(touched) <= 1:
                (arms[touched.pop()].conjuncts if touched else anchor_conjuncts).append(c)
                continue
            pair = [_rel_operand(x) for x in c.get('children') or []]
            if c.get('k') == 'NOT_EQUALS' and len(pair) == 2 and all(p in owner for p in pair) \
                    and owner[pair[0]] != owner[pair[1]]:
                inequalities.append((owner[pair[0]], pair[0], owner[pair[1]], pair[1]))
                continue
            ok = False
            break
        if not ok or len(inequalities) > 1:
            continue
        for uid, a in aggregates.items():
            touched = {owner[u] for u in _entities(a) if u in owner}
            if _entities(a) - set(owner) - {anchor} or len(touched) > 1:
                ok = False
                break
            arms[touched.pop() if touched else 0].aggregates.append(a)
        if not ok:
            continue
        candidate = (anchor, arms, anchor_conjuncts, inequalities[0] if inequalities else None, aggregates)
        if best is None or len(arms) > len(best[1]):
            best = candidate
    return best


def _strip_aggregates(e):
    if not isinstance(e, dict):
        return e
    if e.get('k') == 'AGGREGATE_FUNCTION':
        return None
    out = {}
    for key, value in e.items():
        if isinstance(value, dict):
            out[key] = _strip_aggregates(value)
        elif isinstance(value, list):
            out[key] = [_strip_aggregates(v) for v in value]
        else:
            out[key] = value
    return out


def _diagonal(arms, inequality):
    """Unify arm b with arm a through ea = eb: (relationship uid kept,
    node substitution {uid: uid}) or None when the two arms cannot both
    bind one relationship (no shared table), Unsupported when the
    unification needs a label filter or the arms are not single edges."""
    a, ea, b, eb = inequality
    if len(arms[a].rels) != 1 or len(arms[b].rels) != 1:
        raise Unsupported('relationship inequality between multi-edge arms')
    ra, rb = arms[a].rels[ea], arms[b].rels[eb]
    if ra.get('direction') != 'SINGLE' or rb.get('direction') != 'SINGLE' \
            or ra.get('recursive') is not None or rb.get('recursive') is not None:
        raise Unsupported('relationship inequality on a non-simple edge')
    tables = [t for t in ra.get('tables') or [] if t in (rb.get('tables') or [])]
    if not tables:
        return None
    return ea, eb, tables, {rb['src']: ra['src'], rb['dst']: ra['dst']}


def factor(ir, dialect='neug'):
    """Internal Cypher of the factored statement, or None."""
    singles = ir.get('single_queries') or []
    if ir.get('statement_type') != 0 or len(singles) != 1 or ir.get('pre_parts') \
            or ir.get('pre_expressions') or ir.get('post_query'):
        return None
    parts = singles[0].get('parts') or []
    if not parts:
        return None
    plan = _plan(parts[0])
    if plan is None:
        return None
    anchor, arms, anchor_conjuncts, inequality, aggregates = plan
    printer = Printer(dialect)
    _prepare(printer, ir)
    p = printer
    ident = p.dialect.ident
    diagonal = _diagonal(arms, inequality) if inequality else None
    anchor_name = ident(p.names[anchor])
    count_name = [f'{PREFIX}_c{i}' for i in range(len(arms))]
    value_name = {a['uid']: f'{PREFIX}_v{k}' for k, a in enumerate(aggregates.values())}
    diag_name = {a['uid']: f'{PREFIX}_w{k}' for k, a in enumerate(aggregates.values())}
    # COUNT(x), x a node or relationship of the MATCH (never NULL there),
    # COUNT(*): the number of rows, which the arm counts already give
    rows = {uid for uid, a in aggregates.items()
            if a['function'] == 'COUNT_STAR' or a['function'] == 'COUNT' and len(a.get('children') or []) == 1
            and is_entity_ref(a['children'][0])}
    carried = []
    stages = []
    for i, arm in enumerate(arms):
        graph = {'nodes': list(arm.nodes.values()) + [_node(ir, anchor)], 'rels': list(arm.rels.values())}
        patterns = ', '.join(text for text, _ in p._pattern_parts([graph]))
        conditions = [p.expr(c) for c in (anchor_conjuncts if i == 0 else []) + arm.conjuncts]
        counted = ident(p.names[next(iter(arm.rels))]) if arm.rels else '*'
        items = [anchor_name] + carried + [f'count({counted}) AS {count_name[i]}']
        for a in arm.aggregates:
            if a['uid'] in rows:
                continue
            items.append(f'{p.expr(a)} AS {value_name[a["uid"]]}')
        stages.append('MATCH ' + patterns + (' WHERE ' + ' AND '.join(conditions) if conditions else '')
                      + ' WITH ' + ', '.join(items))
        carried += [count_name[i]] + [value_name[a['uid']] for a in arm.aggregates if a['uid'] not in rows]
    a_index = b_index = None
    if inequality and diagonal:
        a_index, ea, b_index, eb = inequality
        kept, dropped, tables, unify = diagonal
        # node classes: ea = eb unifies the endpoints of the two relationships;
        # a class containing the anchor is named by it, another by arm a's node
        rel_a = arms[a_index].rels[kept]
        rel_b = arms[b_index].rels[dropped]
        parent = {}

        def find(x):
            parent.setdefault(x, x)
            while parent[x] != x:
                x = parent[x]
            return x
        for u, v in ((rel_b['src'], rel_a['src']), (rel_b['dst'], rel_a['dst'])):
            ru, rv = find(u), find(v)
            if ru != rv:
                parent[ru] = rv
        members = {}
        for u in list(parent):
            members.setdefault(find(u), set()).add(u)
        classes = {}
        for group in members.values():
            rep = anchor if anchor in group else next(u for u in (rel_a['src'], rel_a['dst']) if u in group)
            for u in group:
                classes[u] = rep
        node_ir = {**arms[a_index].nodes, **arms[b_index].nodes, anchor: _node(ir, anchor)}
        for u, rep in classes.items():
            if not set(node_ir[rep].get('tables') or []) <= set(node_ir[u].get('tables') or []):
                raise Unsupported('diagonal unification needs a label filter')
        saved = dict(p.names)
        for u, rep in classes.items():
            p.names[u] = saved[rep] if rep == anchor else f'{PREFIX}_n_{saved[rep]}'
        p.names[kept] = p.names[dropped] = f'{PREFIX}_e'   # a fresh variable: the arms' are out of scope
        src, dst = ident(p.names[rel_a['src']]), ident(p.names[rel_a['dst']])
        pattern = f'({src})-[{ident(p.names[kept])}{p.dialect.rel_types(tables)}]->({dst})'
        conditions = list(dict.fromkeys(p.expr(c) for c in arms[a_index].conjuncts + arms[b_index].conjuncts))
        items = [anchor_name] + carried + [f'count({ident(p.names[kept])}) AS {PREFIX}_d']
        named = {}
        for arm in (arms[a_index], arms[b_index]):
            for agg in arm.aggregates:
                if agg['uid'] in rows:
                    continue
                text = p.expr(agg)
                if text in named:
                    diag_name[agg['uid']] = named[text]
                    continue
                named[text] = diag_name[agg['uid']]
                items.append(f'{text} AS {diag_name[agg["uid"]]}')
        p.names = saved
        stages.append(f'OPTIONAL MATCH {pattern}' + (' WHERE ' + ' AND '.join(conditions) if conditions else '')
                      + ' WITH ' + ', '.join(items))

    def product(skip):
        factors = [count_name[j] for j in range(len(arms)) if j not in skip]
        return ' * '.join(factors) if factors else '1'

    def times(value, skip):
        rest = product(skip)
        return value if rest == '1' else f'{value} * {rest}'

    def zero(name, type_text='INT64'):
        literal = '0.0' if type_text in ('DOUBLE', 'FLOAT') else '0'
        return f'CASE WHEN {name} IS NULL THEN {literal} ELSE {name} END'

    has_diagonal = inequality is not None and diagonal is not None
    both = (a_index, b_index)
    total = product(())
    if has_diagonal:
        total = f'{total} - {times(PREFIX + "_d", both)}'
    outer = [f'sum({total}) AS {PREFIX}_t']
    for i, arm in enumerate(arms):
        for agg in arm.aggregates:
            v = value_name[agg['uid']]
            if agg['uid'] in rows:
                continue
            term = times(v, (i,))
            if has_diagonal and i in both:
                term = f'{term} - {times(zero(diag_name[agg["uid"]], agg["type"]), both)}'
            elif has_diagonal:
                term = f'{times(v, (i,) + both)} * ({count_name[a_index]} * {count_name[b_index]} - {PREFIX}_d)'
            outer.append(f'sum({term}) AS {PREFIX}_o_{v}')
    # one item per distinct expression: the binder merges equal ones
    finals = [f'{zero(PREFIX + "_t")} AS {PREFIX}_n']
    for agg in aggregates.values():
        if agg['uid'] in rows:
            continue
        o = f'{PREFIX}_o_{value_name[agg["uid"]]}'
        finals.append(f'CASE WHEN {PREFIX}_t IS NULL OR {PREFIX}_t = 0 THEN CAST(NULL AS {agg["type"]}) '
                      f'ELSE {o} END AS {value_name[agg["uid"]]}')
    stages.append('WITH ' + ', '.join(outer))
    stages.append('WITH ' + ', '.join(finals))
    value_name.update({uid: f'{PREFIX}_n' for uid in rows})
    p.alias_of = {uid: name for uid, name in value_name.items()}
    p.declared = set(p.names)
    stages.append(p._projection(parts[0]['projection'], parts[0].get('predicate'), len(parts) == 1))
    for index, part in enumerate(parts[1:], start=1):
        p.part_index = index
        stages.append(p._part(part, index == len(parts) - 1))
    return ' '.join(stages)


def _node(ir, uid):
    for single in ir.get('single_queries') or []:
        for clause in (single.get('parts') or [{}])[0].get('reading') or []:
            for graph in clause.get('graphs') or []:
                for node in graph.get('nodes') or []:
                    if node['uid'] == uid:
                        return node
    raise Unsupported('anchor node')


def _prepare(printer, ir):
    """The state Printer.print sets up before printing parts."""
    printer.final_with = False
    printer.output_names, printer.restored_names, printer.generated_names = [], {}, {}
    printer.names = printer._assign_names(ir)
    printer.statement = ir
    printer._name_paths(ir)
    tables = {}

    def collect(value):
        if isinstance(value, dict):
            if value.get('kind') in ('NODE', 'REL') and 'tables' in value and 'uid' in value:
                tables.setdefault(value['uid'], value.get('tables') or [])
            for child in value.values():
                collect(child)
        elif isinstance(value, list):
            for child in value:
                collect(child)
    collect(ir)
    printer.dialect.entity_tables = tables
    printer.dialect.printer_names = printer.names
    printer.alias_of, printer.declared, printer.part_texts = {}, set(), []
    printer.single_index, printer.part_index, printer.label_override = 0, 0, {}
    printer.in_last_part = False
