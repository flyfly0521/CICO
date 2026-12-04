"""Print Bound IR v2 (engine/bound_ir.h) as Cypher for a target dialect.

Strict by design: a construct whose meaning cannot be reproduced exactly
raises Unsupported and the middleware returns the original query.  Output is
additionally verified by re-binding (canonical.py), so the printer is never
trusted blindly.
"""
import re
from dataclasses import dataclass, field

from .dialects import Dialect, get_dialect
from .canonical import inline_hidden_aggregates
from .errors import Unsupported

INTERNAL_ID = '_ID'
WALK = 1  # QueryRelType::VARIABLE_LENGTH_WALK
SHORTEST, ALL_SHORTEST = 4, 5  # QueryRelType::SHORTEST / ALL_SHORTEST (unweighted)


@dataclass
class Printed:
    cypher: str
    entity_names: dict = field(default_factory=dict)  # entity uid -> printed variable name
    parts: list = field(default_factory=list)         # QueryPart texts (single query only)
    restored_names: dict = field(default_factory=dict)  # final RETURN item index -> original column name
    # (single query index, part index) -> the names the printer gave a
    # binder-synthesised WITH whose items carried none
    generated_names: dict = field(default_factory=dict)


def is_entity_ref(e):
    return e is not None and 'entity' in e


def children_of(e):
    out = list(e.get('children') or [])
    for alt in e.get('alternatives') or []:
        out += [alt.get('when'), alt.get('then')]
    if e.get('else') is not None:
        out.append(e['else'])
    return [c for c in out if c is not None]


def contains_aggregate(e, scope=()):
    """True when `e` aggregates here.  References to columns projected by an
    earlier WITH (uids in `scope`) are plain values, even if they were
    defined by an aggregate."""
    if e is None or e.get('uid') in scope:
        return False
    return e.get('k') == 'AGGREGATE_FUNCTION' or any(contains_aggregate(c, scope) for c in children_of(e))


def iter_entities(value):
    """Yield graph entities (uid, raw, kind) in deterministic order."""
    if isinstance(value, dict):
        if value.get('kind') in ('NODE', 'REL') and 'tables' in value and 'uid' in value:
            yield value['uid'], value.get('raw', ''), value['kind']
        elif is_entity_ref(value):
            yield value['entity'], value.get('raw', ''), value.get('entity_kind', 'NODE')
        for child in value.values():
            yield from iter_entities(child)
    elif isinstance(value, list):
        for child in value:
            yield from iter_entities(child)


class Printer:
    def __init__(self, dialect=None, *, explicit_ids=False):
        self.explicit_ids = explicit_ids
        self.dialect = dialect if isinstance(dialect, Dialect) else get_dialect(dialect or 'neug')

    # ------------------------------------------------------------- naming
    def _assign_names(self, statement):
        taken = set()

        def collect(value):
            if isinstance(value, dict):
                if 'names' in value and isinstance(value['names'], list):
                    taken.update(value['names'])
                if value.get('kind') == 'UNWIND' and value.get('out'):
                    taken.add(value['out'].get('name', ''))
                for child in value.values():
                    collect(child)
            elif isinstance(value, list):
                for child in value:
                    collect(child)
        collect(statement)
        entities, seen = [], set()
        for uid, raw, kind in iter_entities(statement):
            if uid not in seen:
                seen.add(uid)
                entities.append((uid, raw, kind))
        taken.update(raw for _, raw, _ in entities if raw)
        names, used, counter = {}, set(), 0
        for uid, raw, kind in entities:
            # A user-written name can repeat only across disjoint scopes (e.g.
            # `WITH collect(z) AS zs UNWIND zs AS z`), so it is kept as is.
            name = raw
            if not name:
                base = name or ('cico_n' if kind == 'NODE' else 'cico_r')
                while True:
                    counter += 1
                    name = f'{raw}_cico{counter}' if raw else f'{base}{counter}'
                    if name not in taken and name not in used:
                        break
            used.add(name)
            names[uid] = name
        return names

    # ---------------------------------------------------------- statement
    def print(self, statement, final_with=False, output_columns=None):
        """final_with: end with `WITH ...` instead of `RETURN ...` so that a
        caller can append clauses (used to build index materializations).
        output_columns: the original statement's output columns ([name, type]);
        an un-aliased RETURN item whose expression the rewrite replaced (e.g.
        `person.id` read as `post.creatorId`) is aliased to the original
        column name, which the binder derived from the original expression."""
        self.final_with = final_with
        self.output_names = [re.sub(r'^_\d+_', '', name) for name, _ in output_columns or []]
        self.restored_names = {}
        self.generated_names = {}
        if not statement or statement.get('unsupported') or statement.get('statement_type') != 0:
            raise Unsupported('non-query statement')
        if statement.get('pre_parts') or statement.get('pre_expressions') or statement.get('post_query'):
            raise Unsupported('pre/post query parts')
        self.names = self._assign_names(statement)
        self.statement = statement
        self._name_paths(statement)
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
        collect(statement)
        # Dialects with schema mappings (Neo4j) need entity tables and names.
        self.dialect.entity_tables = tables
        self.dialect.printer_names = self.names
        singles = statement.get('single_queries') or []
        if not singles:
            raise Unsupported('empty query')
        texts = []
        for index, single in enumerate(singles):
            self.single_index = index
            texts.append(self._single(single))
        flags = statement.get('union_all') or []
        if final_with and len(texts) > 1:
            raise Unsupported('UNION source cannot be continued')
        if len(flags) != len(texts) - 1:
            raise Unsupported('union flags')
        out = texts[0]
        for flag, text in zip(flags, texts[1:]):
            out += (' UNION ALL ' if flag else ' UNION ') + text
        parts = self.part_texts if len(texts) == 1 else []
        return Printed(self.dialect.finish(out), dict(self.names), parts, dict(self.restored_names),
                       dict(self.generated_names))

    def _single(self, single):
        parts = single.get('parts') or []
        if not parts:
            raise Unsupported('query without parts')
        self.alias_of = {}
        self.declared = set()
        self.part_texts = []
        for i, p in enumerate(parts):
            self.part_index = i
            self.part_texts.append(self._part(p, i == len(parts) - 1 and not getattr(self, 'final_with', False)))
        return ' '.join(self.part_texts)

    def _part(self, part, last):
        self.in_last_part = last   # dialects may print the final projection differently
        if part.get('updating'):
            raise Unsupported('updating clauses')
        out = [self._clause(c) for c in part.get('reading') or []]
        if part.get('projection') is None:
            raise Unsupported('query part without projection')
        out.append(self._projection(part['projection'], part.get('predicate'), last))
        return ' '.join(out)

    def _clause(self, clause):
        kind = clause.get('kind')
        if kind == 'MATCH':
            if clause.get('has_hint'):
                raise Unsupported('join hint')
            self.label_override, predicate = self.dialect.fold_node_labels(
                clause.get('graphs'), clause.get('predicate'), self.declared)
            text = self.dialect.match_text('OPTIONAL MATCH' if clause.get('optional') else 'MATCH',
                                           self._pattern_parts(clause.get('graphs')), predicate)
            self.label_override = {}
        elif kind == 'UNWIND':
            out = clause.get('out') or {}
            if is_entity_ref(out):
                # UNWIND of a node list binds a graph entity.
                name = self.names.get(out['entity'])
                self.declared.add(out['entity'])
            else:
                name = out.get('name')
            if not name:
                raise Unsupported('UNWIND without variable')
            text = f"UNWIND {self.expr(clause['in'])} AS {self.dialect.ident(name)}"
        else:
            raise Unsupported(f"reading clause type {clause.get('clause_type')}")
        extra = self.dialect.pending_predicates()
        if kind != 'MATCH':
            predicate = clause.get('predicate')
        conditions = ([self.expr(predicate)] if predicate is not None else []) + extra
        if conditions:
            if kind != 'MATCH':
                raise Unsupported('predicate on UNWIND')
            text += ' WHERE ' + ' AND '.join(conditions)
        return text

    # ----------------------------------------------------------- patterns
    def _node(self, node):
        name = self.names[node['uid']]
        if node['uid'] in self.declared:
            return f'({self.dialect.ident(name)})'
        self.declared.add(node['uid'])
        label = (getattr(self, 'label_override', None) or {}).get(node['uid'])
        if label is not None:
            return f'({self.dialect.ident(name)}:{self.dialect.ident(label)})'
        return '(' + self.dialect.node_pattern(name, node.get('tables') or []) + ')'

    def _rel(self, rel):
        name = self.dialect.ident(self.names[rel['uid']])
        self.declared.add(rel['uid'])
        types = self.dialect.rel_types(rel.get('tables') or [])
        recursive = rel.get('recursive')
        if recursive is None:
            if rel.get('rel_type', 0) != 0:
                raise Unsupported('recursive relationship without bounds')
            return f'[{name}{types}]'
        kind = rel.get('rel_type')
        if recursive.get('unsupported') or not (kind == WALK and recursive.get('semantic', 0) == 0
                                                 or kind in (SHORTEST, ALL_SHORTEST) and not recursive.get('weighted')):
            raise Unsupported('non-walk recursive relationship')
        predicates = [recursive.get('rel_predicate'), recursive.get('node_predicate')]
        if any(predicates):
            # `*l..u (r, n | WHERE <rel predicate> AND <node predicate>)` over the
            # recursive pattern's own relationship and node variables.
            inner_rel, inner_node = recursive.get('inner_rel'), recursive.get('inner_node')
            if kind != WALK or recursive.get('weighted') or not inner_rel or not inner_node \
                    or inner_rel['uid'] not in self.names or inner_node['uid'] not in self.names:
                raise Unsupported('recursive relationship with predicates')
            inner = (f"({self.dialect.ident(self.names[inner_rel['uid']])}, "
                     f"{self.dialect.ident(self.names[inner_node['uid']])} | WHERE "
                     + ' AND '.join(self.expr(p) for p in predicates if p) + ')')
            return f"[{name}{types}{self.dialect.var_length(recursive['lower'], recursive['upper'])} {inner}]"
        if recursive.get('weighted'):
            raise Unsupported('weighted recursive relationship')
        if kind != WALK:
            return f"[{name}{types}{self.dialect.shortest_length(kind == ALL_SHORTEST, recursive['lower'], recursive['upper'])}]"
        return f"[{name}{types}{self.dialect.var_length(recursive['lower'], recursive['upper'])}]"

    def _graphs(self, graphs):
        return ', '.join(text for text, _ in self._pattern_parts(graphs))

    def _name_paths(self, statement):
        """Named paths.  The IR keeps a path only where it is used, as a PATH
        expression over [start node, relationship, end node]; the MATCH that
        binds it prints `name = (start)-[...]-(end)` (single-relationship
        paths, e.g. `path = (a)-[:KNOWS* ALL SHORTEST 1..]-(b)`)."""
        self.path_of_rel, self.path_name = {}, {}
        taken = set(self.names.values())

        def walk(value):
            if isinstance(value, dict):
                if value.get('k') == 'PATH' and value.get('uid') not in self.path_name:
                    children = value.get('children') or []
                    if len(children) != 3 or not all(is_entity_ref(c) for c in children) \
                            or children[1].get('entity_kind') != 'REL':
                        raise Unsupported('path expression')
                    name = re.sub(r'^_\d+_', '', value['uid']) or 'cico_path'
                    if not re.fullmatch(r'[A-Za-z_][A-Za-z0-9_]*', name) or name in taken:
                        name = f'cico_path{len(self.path_name) + 1}'
                    taken.add(name)
                    self.path_name[value['uid']] = name
                    self.path_of_rel[children[1]['entity']] = (name, children[0]['entity'], children[2]['entity'])
                for child in value.values():
                    walk(child)
            elif isinstance(value, list):
                for child in value:
                    walk(child)
        walk(statement)

    def _pattern_parts(self, graphs):
        """[(pattern text, relationship IR or None)], one per relationship
        plus one per isolated node."""
        if not graphs:
            raise Unsupported('MATCH without graphs')
        segments = []
        for graph in graphs:
            nodes = {n['uid']: n for n in graph.get('nodes') or []}
            touched = set()
            for rel in graph.get('rels') or []:
                if rel['src'] not in nodes or rel['dst'] not in nodes:
                    raise Unsupported('relationship endpoint outside its query graph')
                touched.update((rel['src'], rel['dst']))
                path = self.path_of_rel.get(rel['uid'])
                first, second = rel['src'], rel['dst']
                if path is not None and (path[1], path[2]) != (first, second):
                    # the path lists its nodes from its start: an undirected
                    # relationship is printed from there
                    if rel.get('direction') != 'BOTH' or (path[2], path[1]) != (first, second):
                        raise Unsupported('path direction')
                    first, second = second, first
                body = self._rel(rel)
                src, dst = self._node(nodes[first]), self._node(nodes[second])
                prefix = f'{self.dialect.ident(path[0])} = ' if path is not None else ''
                if rel.get('direction') == 'SINGLE':
                    text = f'{src}-{body}->{dst}'
                elif rel.get('direction') == 'BOTH':
                    text = f'{src}-{body}-{dst}'
                else:
                    raise Unsupported('relationship direction')
                wrapper = self.dialect.shortest_function(rel.get('rel_type') == ALL_SHORTEST) \
                    if rel.get('recursive') is not None and rel.get('rel_type') in (SHORTEST, ALL_SHORTEST) else None
                segments.append((f'{prefix}{wrapper}({text})' if wrapper else prefix + text, rel))
            for uid, node in nodes.items():
                if uid not in touched:
                    segments.append((self._node(node), None))
        return segments

    # --------------------------------------------------------- projection
    def _projection(self, projection, predicate, last):
        projection = inline_hidden_aggregates(projection, self.alias_of)
        expressions = projection.get('expressions') or []
        names = projection.get('names') or []
        if not names and expressions and all(is_entity_ref(e) for e in expressions):
            # Binder-synthesised WITH (e.g. the variadic anchor split's
            # `WITH DISTINCT message`) carries no names; entities keep theirs.
            names = [self.names.get(e['entity']) for e in expressions]
        elif not names and expressions and not last:
            # A binder-synthesised WITH over other items too (a rewrite's
            # `WITH DISTINCT person1.id, person2`): Cypher needs an alias for
            # each expression item. The verification guard compares the
            # selected statement with these names (Printed.generated_names).
            taken = set(self.names.values()) | set(self.alias_of.values())
            names = []
            for e in expressions:
                if is_entity_ref(e):
                    names.append(self.names.get(e['entity']))
                    continue
                counter = len(names) + 1
                while f'cico_w{counter}' in taken:
                    counter += 1
                taken.add(f'cico_w{counter}')
                names.append(f'cico_w{counter}')
            self.generated_names[(getattr(self, 'single_index', 0), getattr(self, 'part_index', 0))] = names
        if not expressions or len(names) != len(expressions):
            raise Unsupported('projection names')
        self._check_grouping(projection)
        items, new_alias, projected_entities = [], {}, set()
        originals = getattr(self, 'output_names', None) or []
        single = len((getattr(self, 'statement', None) or {}).get('single_queries') or []) == 1
        if not (last and single and len(originals) == len(expressions)):
            originals = [None] * len(expressions)
        for position, (e, name, original) in enumerate(zip(expressions, names, originals)):
            if is_entity_ref(e):
                own = self.names.get(e['entity'])
                if own != name and (last or own is None or own in projected_entities):
                    # A renamed entity is referenced by its uid afterwards, so
                    # an intermediate WITH may keep the entity's own name; the
                    # final RETURN's column name, or a second copy, may not.
                    raise Unsupported('graph entity projected under a different name')
                projected_entities.add(own)
                items.append(self.dialect.ident(own))
                continue
            text = self.expr(e)
            if not name:
                # Un-aliased item: the binder derives the column name itself
                # (verified through the output column contract).
                if original and e.get('k') == 'PROPERTY' and re.fullmatch(r'\w+\.\w+', original) \
                        and text.replace('`', '') != original:
                    # The rewritten item may keep the original unique name
                    # while its text changed; the binder names a column
                    # after the text, so the original name is restored.
                    items.append(f'{text} AS {self.dialect.ident(original)}')
                    new_alias[e['uid']] = original
                    self.restored_names[position] = original
                    continue
                items.append(text)
                continue
            items.append(text if text == self.dialect.ident(name) else f'{text} AS {self.dialect.ident(name)}')
            new_alias[e['uid']] = name
        out = ('RETURN' if last else 'WITH') + (' DISTINCT ' if projection.get('distinct') else ' ') + ', '.join(items)
        order_by, ascending = projection.get('order_by') or [], projection.get('ascending') or []
        if len(order_by) != len(ascending):
            raise Unsupported('sorting orders')
        if order_by:
            saved = self.alias_of
            self.alias_of = {**saved, **new_alias}
            out += ' ORDER BY ' + ', '.join(self.expr(e) + ('' if asc else ' DESC')
                                            for e, asc in zip(order_by, ascending))
            self.alias_of = saved
        if projection.get('skip') is not None:
            out += ' SKIP ' + self.expr(projection['skip'])
        if projection.get('limit') is not None:
            out += ' LIMIT ' + self.expr(projection['limit'])
        self.alias_of = new_alias
        if predicate is not None:
            if last:
                raise Unsupported('predicate after RETURN')
            out += ' WHERE ' + self.expr(predicate)
        return out

    def _check_grouping(self, projection):
        scope = self.alias_of
        expressions = projection.get('expressions') or []
        aggregating = any(contains_aggregate(e, scope) for e in expressions)
        group_by = {e['uid'] for e in projection.get('group_by') or []}
        if not aggregating:
            if group_by:
                raise Unsupported('grouping keys without aggregation')
            return
        implicit = {e['uid'] for e in expressions if not contains_aggregate(e, scope)}
        if group_by != implicit:
            raise Unsupported('explicit grouping keys differ from implicit Cypher grouping')

    # -------------------------------------------------------- expressions
    def entity_name(self, uid):
        if uid in self.alias_of:
            return self.alias_of[uid]
        if uid not in self.names:
            raise Unsupported('reference to an unknown graph entity')
        return self.names[uid]

    def expr(self, e):
        if e is None:
            raise Unsupported('missing expression')
        uid = e.get('uid')
        if uid in self.alias_of and not is_entity_ref(e):
            return self.dialect.ident(self.alias_of[uid])
        kind = e.get('k')
        if kind == 'PATH' and uid in getattr(self, 'path_name', {}):
            return self.dialect.ident(self.path_name[uid])
        if e.get('unsupported'):
            raise Unsupported(f'expression {kind}')
        if is_entity_ref(e):
            return self.dialect.ident(self.entity_name(e['entity']))
        if kind in ('EQUALS', 'NOT_EQUALS') and len(e.get('children') or []) == 2:
            # `x = y` compares internal IDs when both sides are entity IDs. If
            # only one is (e.g. id(k) = id(rel), rel an UNWIND variable), the
            # bare `k` would compare a relationship with an ID: print id(k).
            ids = [c.get('k') == 'PROPERTY' and c.get('property') == INTERNAL_ID for c in e['children']]
            if ids[0] != ids[1] and not self.explicit_ids:
                args = [f'id({self.expr(c)})' if is_id else self.expr(c)
                        for c, is_id in zip(e['children'], ids)]
                return self.dialect.function(kind, args, e)
        if kind == 'PROPERTY':
            owner = self.entity_name(e['owner']) if (e['owner'] in self.names or e['owner'] in self.alias_of) \
                else None
            if owner is None:
                raise Unsupported('property of an unknown owner')
            if e['property'] == INTERNAL_ID:
                identifier = self.dialect.ident(owner)
                return f'id({identifier})' if self.explicit_ids else identifier
            if e['property'].upper() == '_LENGTH':
                # the hidden length property NeuG binds length(path) of a recursive relationship to
                return self.dialect.path_length(owner, e['owner'])
            return self.dialect.property(owner, e['property'], e['owner'])
        if kind == 'LITERAL':
            return self.dialect.literal(e['value'])
        if kind == 'PARAMETER':
            return self.dialect.parameter(e['name'])
        if kind == 'VARIABLE':
            if not e.get('name'):
                raise Unsupported('anonymous variable')
            return self.dialect.ident(e['name'])
        if kind == 'CASE_ELSE':
            special = self.dialect.special_expression(e, self)
            if special is not None:
                return special
            alternatives = e.get('alternatives') or []
            if not alternatives:
                raise Unsupported('CASE without alternatives')
            text = 'CASE' + ''.join(f" WHEN {self.expr(a['when'])} THEN {self.expr(a['then'])}" for a in alternatives)
            if e.get('else') is not None:
                text += ' ELSE ' + self.expr(e['else'])
            return text + ' END'
        if 'subquery' in e:
            return self._subquery(e)
        children = e.get('children') or []
        special = self.dialect.special_expression(e, self)
        if special is not None:
            return special
        if kind == 'AGGREGATE_FUNCTION':
            return self.dialect.aggregate(e['function'], [self.expr(c) for c in children], e.get('distinct', False))
        function = e.get('function', kind)
        if function == 'LABEL' and children and children[0].get('k') == 'PROPERTY' \
                and children[0].get('property') == INTERNAL_ID:
            return self.dialect.label_of(self.expr(children[0]))
        return self.dialect.function(function, [self.expr(c) for c in children], e)

    def _subquery(self, e):
        if e.get('has_hint') or e.get('subquery') not in ('EXISTS', 'COUNT'):
            raise Unsupported('subquery shape')
        text = f"{e['subquery']} {{ {self.dialect.match_text('MATCH', self._pattern_parts(e.get('graphs')), e.get('where'))}"
        conditions = ([self.expr(e['where'])] if e.get('where') is not None else []) + self.dialect.pending_predicates()
        if conditions:
            text += ' WHERE ' + ' AND '.join(conditions)
        return text + ' }'


def print_statement(statement, dialect='neug'):
    return Printer(dialect).print(statement)
