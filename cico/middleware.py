"""CICO index middleware: Cypher in, Cypher out.

    mw = IndexMiddleware(schema='graph.yaml', dialect='kuzu', constraints='constraints/ldbc-snb.yaml')
    mw.execute("ALTER TABLE PERSON ADD likeCount INT64")          # carrier DDL (optional)
    mw.execute("FILL PERSON(likeCount) FROM (MATCH ... RETURN p.id, count(*))")   # always NeuG semantics
    r = mw.execute("MATCH ... RETURN ...", parameters={'tag': 'Rumi'})
    r.cypher, r.rewritten, r.reason, r.indexes

Indexes are written into the middleware at runtime with FILL statements; a
missing FILL target column (or relationship table) is inferred from the
source query and added to the middleware's schema.  Every rewrite is printed
for the target dialect and verified by re-binding; on any doubt the original
query is returned unchanged.
"""
import datetime
import json
import re
import threading
from collections import OrderedDict
from dataclasses import asdict, dataclass, field, replace
from pathlib import Path

from .canonical import canonical, first_difference, raw_names, rel_pairs_of
from .engine import Engine, EngineError
from .errors import Unsupported
from .printer import Printer
from .profiles import get_profile
from .schema import Schema, SchemaError
from . import queryparts
from .statements import classify, parse_fill, split_script, strip_comments


@dataclass
class Result:
    kind: str                       # query | fill | ddl | noop | error
    ok: bool = True
    cypher: str = ''                # statement for the target system
    original: str = ''
    rewritten: bool = False
    reason: str = ''
    detail: str = ''
    indexes: list = field(default_factory=list)
    columns: list = field(default_factory=list)
    index_id: str = ''
    entries: list = field(default_factory=list)
    inferred_ddl: list = field(default_factory=list)
    schema_changed: bool = False
    route: str = ''
    specialized: list = field(default_factory=list)   # parameters inlined as literals
    parts: list = field(default_factory=list)         # rewritten QueryPart numbers (1-based)
    proofs: list = field(default_factory=list)        # checked local semantic rules (not Lean certificates)
    premises: list = field(default_factory=list)      # declared constraints the rewrite relies on

    def to_dict(self):
        return asdict(self)


def internal_literal(value):
    """A parameter value as an internal (NeuG) Cypher literal."""
    if value is None:
        return 'NULL'
    if isinstance(value, bool):
        return 'true' if value else 'false'
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        text = repr(value)
        return text if any(c in text for c in '.eEn') else text + '.0'
    if isinstance(value, str):
        return "'" + value.replace('\\', '\\\\').replace("'", "\\'") + "'"
    if isinstance(value, datetime.datetime):
        from .normalize import timestamp_text
        if value.tzinfo is not None:
            # An aware value denotes an instant; internal TIMESTAMPs are UTC.
            value = value.astimezone(datetime.timezone.utc).replace(tzinfo=None)
        return f"TIMESTAMP('{timestamp_text(value)}')"
    if isinstance(value, datetime.date):
        return f"DATE('{value.isoformat()}')"
    if isinstance(value, (list, tuple)):
        return '[' + ', '.join(internal_literal(v) for v in value) + ']'
    raise ValueError(f'cannot inline parameter value {value!r}')


def inline_parameters(internal, values):
    """Replace `$name` references (outside strings) by literals."""
    from .neo4j import render, tokenize
    tokens = tokenize(internal)
    for token in tokens:
        if token.kind == 'param':
            name = token.text[1:].strip('`')
            if name in values:
                token.text = internal_literal(values[name])
                token.kind = 'literal'
    return render(tokens)


def infer_parameter_types(parameters):
    types = {}
    for name, value in (parameters or {}).items():
        if isinstance(value, bool):
            types[name] = 'BOOL'
        elif isinstance(value, int):
            types[name] = 'INT64'
        elif isinstance(value, float):
            types[name] = 'DOUBLE'
        elif isinstance(value, str):
            types[name] = 'STRING'
        elif isinstance(value, datetime.datetime):
            types[name] = 'TIMESTAMP'
        elif isinstance(value, datetime.date):
            types[name] = 'DATE'
        elif isinstance(value, list) and value and all(isinstance(v, str) for v in value):
            types[name] = 'STRING[]'
        elif isinstance(value, list) and value and all(isinstance(v, int) and not isinstance(v, bool) for v in value):
            types[name] = 'INT64[]'
        else:
            types[name] = 'ANY'
    return types


NEUG_REJECTS = re.compile(r'^\s*(Not supported|Unsupported|Parser exception|Catalog exception: function'
                          r'|Binder exception: Cannot match a built-in function)')


def neug_rejects(error):
    """NeuG's own verdict that a construct is outside its language (parser,
    function catalog, missing overload, explicitly unsupported feature): the
    QueryPart cannot be converted.  Internal errors (assertions, crashes) are
    not matched here; they are conversion bugs to fix."""
    return bool(NEUG_REJECTS.match(str(error.response.get('error', ''))))


def _used(types, text):
    """Parameter types restricted to the parameters `text` references (the
    binder rejects declared parameters a statement does not use)."""
    from .neo4j import tokenize
    from .syntax import parameter_names
    names = parameter_names(tokenize(text))
    return {k: v for k, v in types.items() if k in names}


def _columns(columns):
    """Un-aliased output columns are named after an internal unique name
    (`_6_person.id`); compare them without the binder's numeric prefix."""
    return [[re.sub(r'^_\d+_', '', name), type_name] for name, type_name in columns or []]


class IndexMiddleware:
    def __init__(self, schema, stats=None, profile='neug', verify=True, engine_binary=None,
                 engine_log=None, cache_size=4096, specialize=True, scope='part', *, dialect=None,
                 constraints=None):
        """`dialect` (alias: `profile`) names the target's dialect declaration
        (profiles.py: neug | kuzu | neo4j | registered ones) or is a Profile.
        Queries are read and rewrites printed in it; FILL sources are always
        NeuG.  `constraints`: shared constraints file of the dataset
        (constraints/<dataset>.yaml), overriding the declaration's own."""
        if dialect is not None:
            profile = dialect
        self.specialize = specialize
        # 'part': rewrite each QueryPart on its own (the wiki's QueryPart
        # theorem); 'query': hand the whole statement to RewriterV4 (M1 mode).
        if scope not in ('part', 'query'):
            raise ValueError(f'scope must be part or query, not {scope!r}')
        self.scope = scope
        self.schema = schema if isinstance(schema, Schema) else Schema.from_file(schema)
        self.stats = Path(stats).read_text() if stats else None
        self.profile = get_profile(profile, constraints=constraints) if isinstance(profile, str) else profile
        if constraints is not None and not isinstance(profile, str):
            from .constraints import Constraints, load_constraints
            self.profile.constraints = (constraints if isinstance(constraints, Constraints)
                                        else load_constraints(constraints))
        self.constraints = self.profile.constraints
        if hasattr(self.profile.frontend, 'use_constraints'):
            self.profile.frontend.use_constraints(self.constraints)
        self.printer = Printer(self.profile.dialect)
        self.profile.dialect.set_schema(self.schema)
        if hasattr(self.profile.frontend, 'set_schema'):
            self.profile.frontend.set_schema(self.schema)
        self.frontend = self.profile.frontend
        self.verify = verify
        self._engine_args = (engine_binary, engine_log)
        self.engine_restarts = 0
        self.engine = Engine(engine_binary, engine_log)
        self.failed = self.engine.load(self.schema.to_yaml(), self.stats).get('failed_candidates', [])
        self.fills = OrderedDict()      # index id -> internal FILL texts
        self._cache = OrderedDict()
        self._cache_size = cache_size
        self._lock = threading.RLock()
        self.registry = None   # IndexRegistry recording this middleware's indexes, if any

    def close(self):
        self.engine.close()

    def constraint_checks(self):
        """[{constraint, cypher}] counting violations of each declared
        constraint on the target database; every count must be 0 before
        rewrites that list it in Result.premises are trusted."""
        return self.constraints.checks() if self.constraints is not None else []

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    # --------------------------------------------------------------- API
    def execute(self, statement, parameters=None, parameter_types=None, index_id=None):
        kind = classify(statement)
        with self._lock:
            try:
                native = self.profile.semantics.native_ddl
                if native and re.match(native, statement, re.I):
                    return Result('ddl', cypher=statement, original=statement, reason='target_ddl', route='target')
                if kind in ('fill', 'drop_index') and self.registry is not None:
                    return self._registry_change(kind, statement, parameters)
                if kind == 'fill':
                    return self.register_fill(statement, index_id)
                if kind == 'drop_index':
                    from .registry import parse_drop_index
                    parsed = parse_drop_index(statement)
                    if parsed is None:
                        raise ValueError('expected DROP_INDEX [IF EXISTS] TABLE(columns)')
                    # In-memory ids keep the table spelling of the FILL; ids
                    # compare with the table name case-insensitively.
                    key = lambda i: (i.partition('(')[0].upper(), i.partition('(')[2])  # noqa: E731
                    found = next((i for i in self.fills if key(i) == key(parsed[0])), None)
                    if found is not None:
                        self.drop_index(found)
                    return Result('drop_index', ok=found is not None or parsed[1], cypher=statement,
                                  original=statement, index_id=found or parsed[0],
                                  reason='removed' if found else 'not_found')
                if kind == 'ddl' and self.registry is not None:
                    # With a registry, carriers are declared by the indexes
                    # themselves; a standalone DDL is the target's own.
                    return Result('ddl', cypher=statement, original=statement, reason='target_ddl', route='target')
                if kind == 'ddl':
                    return self.apply_ddl(statement)
                if kind == 'noop':
                    return Result('noop', cypher=statement, original=statement, reason='ignored')
                return self.rewrite(statement, parameters, parameter_types)
            except (SchemaError, EngineError, Unsupported, ValueError) as error:
                return Result('error', ok=False, cypher=statement, original=statement,
                              reason=type(error).__name__, detail=str(error))
            finally:
                if not self.engine.alive():
                    self._restart_engine()

    def _registry_change(self, kind, statement, parameters):
        """FILL / DROP_INDEX with a registry: recorded, validated, built.
        reason: <added|changed|unchanged|removed>:<active|pending> or
        failed:<stage>."""
        from .registry import RegistryError, parse_drop_index
        try:
            if kind == 'fill':
                report = self.registry.fill(statement, parameters)
            else:
                parsed = parse_drop_index(statement)
                if parsed is None:
                    raise RegistryError('parse', 'expected DROP_INDEX [IF EXISTS] TABLE(columns)')
                report = self.registry.drop(*parsed)
        except RegistryError as error:
            return Result(kind, ok=False, cypher=statement, original=statement, reason=f'failed:{error.stage}',
                          detail=str(error), index_id=error.index_id or '')
        (change,) = report['changes']
        iid = change['index_id']
        state = '' if kind == 'drop_index' else (':active' if iid in report['active'] else ':pending')
        return Result(kind, cypher=statement, original=statement, index_id=iid, reason=change['status'] + state,
                      detail=json.dumps({k: report[k] for k in ('built', 'pending', 'active', 'failed')},
                                        ensure_ascii=False))

    def _restart_engine(self):
        """The engine died during a request (e.g. its memory cap, see
        engine._limit_memory): start a new one with the same schema and FILLs.
        The failed request has already returned its input unchanged."""
        self.engine.close()
        self.engine = Engine(*self._engine_args)
        self.engine_restarts += 1
        self.failed = self.engine.load(self.schema.to_yaml(), self.stats).get('failed_candidates', [])
        for index_id, texts in self.fills.items():
            self.engine.register(index_id, texts)

    def execute_script(self, text):
        return [self.execute(s) for s in split_script(text)]

    def register_neo4j_index(self, script, index_id=None, parameters=None):
        """Register Neo4j MATCH/SET and derived MERGE materializations.

        The supplied script describes already built (or caller-built) indexes.
        This method compiles and registers metadata only; it never executes SQL.
        All definitions must translate and bind, otherwise registration rolls back.
        """
        from .neo4j_indexes import definitions
        if self.profile.name != 'neo4j':
            raise ValueError('Neo4j index scripts require the neo4j dialect')
        with self._lock:
            previous_schema = self.schema.copy()
            previous_fills = self.fills.copy()
            try:
                defaults = {}
                groups = definitions(script, self.frontend, self.schema, parameters, defaults)
                # Infer all endpoint partitions together before the first
                # branch creates a relationship carrier (e.g. Post->Post and
                # Comment->Post in ROOT_POST).
                candidate = self.schema.copy()
                inferred_by_group = [[] for _ in groups]
                for group_number, fills in enumerate(groups):
                    first = parse_fill(fills[0])
                    if not first.columns and candidate.table(first.table)[0] is None:
                        pairs = set()
                        for text in fills:
                            bound = self.engine.bind(parse_fill(text).source)
                            src = self._owner_tables(bound['ir'], 0)
                            dst = self._owner_tables(bound['ir'], 1)
                            if not src or not dst:
                                raise SchemaError('Cannot infer Neo4j derived edge endpoints')
                            pairs.update((s, d) for s in src for d in dst)
                        candidate.create_rel_table(first.table, sorted(pairs), [])
                        body = ', '.join(f'FROM {src} TO {dst}' for src, dst in sorted(pairs))
                        inferred_by_group[group_number].append(f'CREATE REL TABLE {first.table}({body})')
                for group_number, fills in enumerate(groups):
                    for text in fills:
                        inferred_by_group[group_number].extend(self._infer_carriers(parse_fill(text), candidate))
                candidate.defaults.update(defaults)
                if candidate.to_yaml() != self.schema.to_yaml() or defaults:
                    self._reload(candidate)
                results = []
                for i, fills in enumerate(groups):
                    name = (index_id if len(groups) == 1 else f'{index_id}:{i + 1}') if index_id else None
                    result = self.register_index(fills, name)
                    result.inferred_ddl = inferred_by_group[i] + result.inferred_ddl
                    result.schema_changed = result.schema_changed or bool(inferred_by_group[i])
                    results.append(result)
                return results
            except Exception:
                self.fills = previous_fills
                self._reload(previous_schema)
                self._restart_engine()
                raise

    def indexes(self):
        response = self.engine.indexes()
        return dict(indexes=response['indexes'], failed=response.get('failed_candidates', []),
                    fills=dict(self.fills))

    def drop_index(self, index_id):
        with self._lock:
            dropped = self.engine.drop(index_id)['dropped']
            self.fills.pop(index_id, None)
            self._cache.clear()
            return dropped

    # --------------------------------------------------------------- DDL
    def apply_ddl(self, statement, *, input_dialect=None):
        if input_dialect not in (None, 'neug'):
            raise ValueError('input_dialect must be None (profile) or neug')
        internal = statement if input_dialect == 'neug' else self.frontend.ddl_to_internal(statement)
        candidate = self.schema.copy()
        changed = candidate.apply_ddl(internal)
        if changed:
            self._reload(candidate)
        return Result('ddl', cypher=statement, original=statement, schema_changed=changed,
                      reason='applied' if changed else 'no_change')

    def _reload(self, schema):
        response = self.engine.load(schema.to_yaml(), self.stats)
        self.schema = schema
        self.profile.dialect.set_schema(schema)
        if hasattr(self.profile.frontend, 'set_schema'):
            self.profile.frontend.set_schema(schema)
        self.failed = response.get('failed_candidates', [])
        self._cache.clear()
        return response

    # -------------------------------------------------------------- FILL
    def register_fill(self, statement, index_id=None):
        """Register one FILL statement as an index (id defaults to TABLE(cols)).
        The FILL source is read with NeuG semantics, whatever the dialect."""
        return self.register_index([statement], index_id)

    def register_index(self, fills, index_id=None, *, input_dialect=None):
        """Register an index made of one or more FILL branches, all or none.
        Missing carrier columns / relationship tables are inferred from the
        FILL source queries and added to the middleware schema.

        FILL is NeuG: its source query is bound with NeuG semantics in every
        dialect (e.g. no Neo4j relationship uniqueness), so it is never sent
        through the target frontend.  `input_dialect` is kept for callers of
        the earlier API; only None and 'neug' are accepted and mean the same."""
        if input_dialect not in (None, 'neug'):
            raise ValueError('FILL sources are NeuG; input_dialect must be None or neug')
        from .normalize import fold_constants, normalize_temporal_comparisons
        parsed = []
        for statement in fills:
            fill = parse_fill(statement)
            if fill is None:
                raise ValueError(f'Cannot parse FILL statement: {statement[:120]}')
            # The same equivalence-preserving normalization as for queries
            # (_to_internal): canonical temporal literals and literal/property
            # comparison shape. Matchers that compare spellings (DISTINCT
            # prefix shapes, templates) then see one form on both sides.
            source = normalize_temporal_comparisons(fold_constants(fill.source))
            if source != fill.source:
                columns = ', '.join(fill.columns)
                fill = parse_fill(f'FILL {fill.table}({columns}) FROM ({source})') or fill
            parsed.append(fill)
        index_id = index_id or self._default_id(parsed[0])
        texts = [f.text for f in parsed]
        for existing_id, existing in self.fills.items():
            if existing == texts:  # the same definition again (shared index scripts)
                return Result('fill', cypher='; '.join(fills), original='; '.join(fills),
                              index_id=existing_id, reason='already_registered')
        if index_id in self.fills:
            raise ValueError(f'Index {index_id} already exists; drop it first')
        candidate = self.schema.copy()
        inferred = []
        for fill in parsed:
            inferred += self._infer_carriers(fill, candidate)
        # The FILL's private group-row state (built with the index, see
        # materialize.py include_internal_state) is readable by rewrites that
        # need group presence; expose it in the middleware schema.
        state_added = False
        for fill in parsed:
            state_added |= self._add_row_count_state(fill, candidate)
        previous = self.schema
        if inferred or state_added:
            self._reload(candidate)
        try:
            response = self.engine.register(index_id, [f.text for f in parsed])
        except EngineError:
            if inferred:
                self._reload(previous)
            raise
        self.fills[index_id] = [f.text for f in parsed]
        self._cache.clear()
        return Result('fill', cypher='; '.join(fills), original='; '.join(fills), index_id=index_id,
                      entries=response['entries'], inferred_ddl=inferred, schema_changed=bool(inferred),
                      reason='registered')

    def _default_id(self, fill):
        base = f"{fill.table}({','.join(fill.columns)})"
        index_id, n = base, 1
        while index_id in self.fills:
            n += 1
            index_id = f'{base}#{n}'
        return index_id

    def _add_row_count_state(self, fill, schema):
        """Add the FILL's `__neug_fill_state_n_rows_*` columns (INT64, DEFAULT 0)."""
        try:
            described = self.engine.request('describe_fill', fill=fill.text)
        except EngineError:
            return False
        kind, _ = schema.table(fill.table)
        if kind is None:
            return False
        added = False
        for column in described.get('target_columns') or []:
            if column.startswith('__neug_fill_state_n_rows_') and not schema.has_property(fill.table, column):
                schema.add_property(fill.table, column, 'INT64')
                schema.defaults[(fill.table.upper(), column)] = '0'
                added = True
        return added

    def _infer_carriers(self, fill, schema):
        """Add missing FILL target columns / relationship table to `schema`.
        Returns the DDL statements (internal dialect) that were inferred."""
        described = self.engine.bind(fill.source)
        outputs = described['columns']
        kind, _ = schema.table(fill.table)
        ddl = []
        if kind is None and self._is_group_child(schema, fill.table):
            return ddl  # one child (GROUP_SRC_DST) of an existing REL group
        if kind is None:
            keys = 2
            if len(outputs) != keys + len(fill.columns):
                raise SchemaError(f'Unknown FILL target table {fill.table}')
            src, dst = (self._owner_tables(described['ir'], i) for i in (0, 1))
            if not src or not dst:
                raise SchemaError(f'Cannot infer endpoints of relationship table {fill.table}')
            pairs = [(s, d) for s in src for d in dst]
            columns = [(c, outputs[keys + i][1]) for i, c in enumerate(fill.columns)]
            schema.create_rel_table(fill.table, pairs, columns)
            body = ', '.join([f'FROM {s} TO {d}' for s, d in pairs] + [f'{c} {t}' for c, t in columns])
            return [f'CREATE REL TABLE {fill.table}({body})']
        keys = 1 if kind == 'NODE' else 2
        if fill.columns and len(outputs) != keys + len(fill.columns):
            raise SchemaError(f'FILL {fill.table}: source returns {len(outputs)} columns, '
                              f'expected {keys} key(s) + {len(fill.columns)} value(s)')
        for i, column in enumerate(fill.columns):
            if not schema.has_property(fill.table, column):
                type_name = outputs[keys + i][1]
                schema.add_property(fill.table, column, type_name)
                ddl.append(f'ALTER TABLE {fill.table} ADD {column} {type_name}')
        return ddl

    @staticmethod
    def _is_group_child(schema, name):
        for edge in schema.edges:
            for pair in edge.get('vertex_type_pair_relations') or []:
                if f"{edge['type_name']}_{pair['source_vertex']}_{pair['destination_vertex']}".upper() == name.upper():
                    return True
        return False

    @staticmethod
    def _owner_tables(ir, position):
        try:
            part = ir['single_queries'][0]['parts'][-1]
            expression = part['projection']['expressions'][position]
        except (KeyError, IndexError, TypeError):
            return None
        owner = expression.get('owner')
        found = []

        def walk(value):
            if isinstance(value, dict):
                if value.get('uid') == owner and value.get('kind') == 'NODE':
                    found.extend(value.get('tables') or [])
                for child in value.values():
                    walk(child)
            elif isinstance(value, list):
                for child in value:
                    walk(child)
        walk(ir)
        return list(dict.fromkeys(found))

    # ------------------------------------------------------ materialization
    def build_statements(self, index_id=None, *, include_internal_state=False):
        """Target-dialect statements that materialize registered indexes:
        [{'index_id', 'fill', 'ddl': [...], 'reset': [...], 'fill_statements': [...]}].
        Run every ddl, then every reset, then every fill statement."""
        from .materialize import Materializer
        m = Materializer(self, include_internal_state=include_internal_state)
        out = []
        for iid, fills in self.fills.items():
            if index_id is not None and iid != index_id:
                continue
            for fill in fills:
                try:
                    built = m.statements(fill)
                    out.append(dict(index_id=iid, fill=fill, ok=True, ddl=built['ddl'],
                                    reset=built['reset'], fill_statements=built['fill']))
                except (Unsupported, EngineError) as error:
                    out.append(dict(index_id=iid, fill=fill, ok=False, error=str(error),
                                    ddl=[], reset=[], fill_statements=[]))
        return out

    # ------------------------------------------------------------ rewrite
    def rewrite(self, cypher, parameters=None, parameter_types=None, embedded_queries=True):
        """A rewritten statement, printed for the target (see _rewrite_statement).
        Kuzu: a bare projection item repeated over one aggregated column is
        read from an UNWIND copy (kuzu_compat), after the verification guard:
        Kuzu 0.10 mis-evaluates the repeated column."""
        result = self._rewrite_statement(cypher, parameters, parameter_types, embedded_queries)
        if result.rewritten and result.cypher and self.profile.dialect.name == 'kuzu':
            from .kuzu_compat import distinct_projection_columns
            result.cypher = distinct_projection_columns(result.cypher)
        return result

    def _rewrite_statement(self, cypher, parameters=None, parameter_types=None, embedded_queries=True):
        """Ordinary pipeline; then, only if it leaves the statement unchanged,
        constraint-backed fallbacks.  Declared constraints a rewrite relied on
        are listed in Result.premises (a superset: probes count as well).
        embedded_queries=False: string-literal queries of a procedure call are
        not looked for (the statement around them, see _rewrite_embedded)."""
        embedded = getattr(self.frontend, 'embedded_queries', None) if embedded_queries else None
        found = embedded(cypher, parameters if self.specialize else None) if embedded is not None else None
        if found is not None:
            return self._rewrite_embedded(cypher, *found, parameters, parameter_types)
        union = queryparts.split_union(strip_comments(cypher))
        if union is not None:
            return self._rewrite_union(cypher, *union, parameters, parameter_types)
        if hasattr(self.frontend, 'premises'):
            self.frontend.premises = set()
        result = self._rewrite_once(cypher, parameters, parameter_types)
        # Some QueryParts rewritten, others not: the constraint-backed stage
        # may rewrite more of them; it is taken only if it does.
        partial = result.rewritten and bool(
            re.search(r'part \d+: (no_index_selected|engine_error)', result.detail or ''))
        # A rewritten statement is retried too: a type conjunct the declared
        # constraints make redundant may keep one FILL out while another is
        # read (BI3: PERSON(countryName) behind City/Country type filters).
        if self.profile.enabled('constraint_retry') and self.constraints is not None                 and self.constraints.items:
            if not self.engine.alive():
                self._restart_engine()     # the ordinary attempt may have hit the memory cap
            relaxed = self._relaxed(cypher, parameters, parameter_types)
            if relaxed is not None and (not result.rewritten
                                        or len(relaxed.parts or []) > len(result.parts or [])
                                        or set(relaxed.indexes) > set(result.indexes)):
                result = relaxed
        if not result.rewritten and self.profile.enabled('path_carriers'):
            if not self.engine.alive():
                self._restart_engine()
            result = self._path_carrier_fallback(cypher, parameters, parameter_types) or result
        if result.rewritten and getattr(self.frontend, 'premises', None):
            result.premises = sorted(set(result.premises) | self.frontend.premises)
        return result

    def _rewrite_union(self, cypher, branches, separators, parameters, parameter_types):
        """UNION [ALL]: rewrite every branch as a statement of its own (each
        with its own verification guard) and join them with the original
        separators.  The output columns of a branch are unchanged by its
        rewrite, so the branches still agree on their columns."""
        results = []
        for branch in branches:
            used = {k: v for k, v in (parameters or {}).items() if '$' + k in branch} if parameters else parameters
            types = {k: v for k, v in parameter_types.items() if '$' + k in branch} \
                if parameter_types else parameter_types
            results.append(self.rewrite(branch, used, types))
        if not any(r.rewritten for r in results):
            best = min(results, key=self._rank)
            notes = ' | '.join(f'branch {n}: {r.reason} {r.detail}'.strip() for n, r in enumerate(results, 1))
            return self._fallback(cypher, best.reason, notes)
        text = results[0].cypher if results[0].rewritten else branches[0]
        for separator, branch, r in zip(separators, branches[1:], results[1:]):
            text += f'\n{separator}\n' + (r.cypher if r.rewritten else branch)
        done = [n for n, r in enumerate(results, 1) if r.rewritten]
        merged = Result('query', cypher=text, original=cypher, rewritten=True, reason='rewritten',
                        route=':'.join(['union'] + [f'branch{n}:{results[n - 1].route}' for n in done]),
                        detail=' | '.join(f'branch {n}: {r.reason} {r.detail}'.strip()
                                          for n, r in enumerate(results, 1) if not r.rewritten or r.detail),
                        columns=results[done[0] - 1].columns)
        for r in results:
            if r.rewritten:
                merged.indexes = sorted(set(merged.indexes) | set(r.indexes))
                merged.proofs.extend(r.proofs)
                merged.premises = sorted(set(merged.premises) | set(r.premises))
                merged.specialized = sorted(set(merged.specialized) | set(r.specialized))
        return merged

    def _rewrite_embedded(self, cypher, tokens, queries, parameters, parameter_types):
        """Queries a procedure runs from string arguments (frontend
        embedded_queries, e.g. a GDS Cypher projection): rewrite each as a
        statement of its own, with its own verification guard, under the
        parameters the procedure passes it, and put the rewritten text back
        into its string literal.  Then the statement around them goes through
        the ordinary QueryPart pipeline: the procedure's part has no internal
        equivalent and stays as written (string arguments included), the
        other parts (e.g. a MATCH ... WITH before the CALL) are rewritten as
        in any statement."""
        results, replacements = [], {}
        for position, text, mapping, *specialized in queries:
            used = {inner: parameters[outer] for inner, outer in mapping.items()
                    if parameters and outer in parameters and '$' + inner in text}
            types = {inner: parameter_types[outer] for inner, outer in mapping.items()
                     if parameter_types and outer in parameter_types and '$' + inner in text}
            r = self.rewrite(text, used or None, types or None)
            results.append(r)
            if r.rewritten:
                replacements[position] = r.cypher
                if specialized:
                    # Specialize only an argument that was successfully rewritten.
                    names = sorted(set(r.specialized) | specialized[0])
                    note = 'valid only for the given values of ' + ', '.join('$' + name for name in names)
                    results[-1] = replace(r, specialized=names, detail=r.detail or note)
        spliced = self.frontend.splice(tokens, replacements) if replacements else cypher
        outer = self.rewrite(spliced, parameters, parameter_types, embedded_queries=False)
        if not replacements and not outer.rewritten:
            best = min(results, key=self._rank)
            notes = ' | '.join(f'query {n}: {r.reason} {r.detail}'.strip() for n, r in enumerate(results, 1))
            notes += f' | statement: {outer.reason} {outer.detail}'.rstrip()
            return self._fallback(cypher, best.reason, notes)
        done = [n for n, r in enumerate(results, 1) if r.rewritten]
        route = ['embedded'] + [f'query{n}:{results[n - 1].route}' for n in done] + \
            ([f'statement:{outer.route}'] if outer.rewritten else [])
        details = [f'query {n}: {r.reason} {r.detail}'.strip()
                   for n, r in enumerate(results, 1) if not r.rewritten or r.detail]
        if outer.detail:
            details.append(f'statement: {outer.detail}')
        merged = Result('query', cypher=outer.cypher if outer.rewritten else spliced, original=cypher,
                        rewritten=True, reason='rewritten', route=':'.join(route), detail=' | '.join(details))
        if outer.rewritten:
            results = results + [outer]
        for r in results:
            if r.rewritten:
                merged.indexes = sorted(set(merged.indexes) | set(r.indexes))
                merged.proofs.extend(r.proofs)
                merged.premises = sorted(set(merged.premises) | set(r.premises))
                merged.specialized = sorted(set(merged.specialized) | set(r.specialized))
        return merged

    def _relaxed(self, cypher, parameters, parameter_types):
        """Retry with constraint-implied simplifications in the frontend
        (typed labels implied by endpoint_labels).  A result that reads a
        non-aggregate projection carrier is accepted only when the declared
        constraints make the carried value a function of its key."""
        constraints = self.constraints
        if constraints is None or not constraints.items:
            return None
        text, premises = (None, set())
        if hasattr(self.frontend, 'key_constants'):
            try:
                text, premises = self.frontend.key_constants(cypher)
            except Unsupported:
                text, premises = None, set()
        self.frontend.relax = True
        try:
            result = self._rewrite_once(text or cypher, parameters, parameter_types)
        finally:
            self.frontend.relax = False
        if not result.rewritten:
            return None
        if text:
            result.original = cypher
        premises = set(premises) if text else set()
        for index_id in result.indexes:
            fd = self._projection_premises(index_id)
            if fd is None:
                return None
            premises |= fd
        result.premises = sorted(set(result.premises) | premises)
        result.route = 'declared_constraints:' + (result.route or '')
        result.proofs = list(result.proofs) + [dict(
            rule='constraint_implied_labels', indexes=result.indexes,
            checks=['typed_labels_implied_by_endpoint_labels', 'round_trip_verified' if self.verify
                    else 'verification_disabled', 'projection_carriers_functional'])]
        return result

    def _projection_premises(self, index_id):
        """Constraints proving that a non-aggregate node-property FILL has
        exactly one witness per key node: at most one (theory.md |G_k| <= 1,
        so the stored value is defined and row multiplicities are kept) and
        at least one (every key is in Read, so the column's DDL default never
        stands for a missing group, e.g. countryName = '' matching $country =
        ''); set() for an aggregate or relation FILL (the theorem applies
        directly), None if unproven."""
        constraints, d = self.constraints, self.profile.dialect
        used = set()
        for fill in self.fills.get(index_id) or []:
            m = re.match(r'^\s*FILL\s+(\w+)\s*\(([^)]*)\)\s*FROM\s*\((.*)\)\s*;?\s*$',
                         re.sub(r'/\*.*?\*/', ' ', fill, flags=re.S), re.S | re.I)
            if not m or not m.group(2).strip():
                continue                        # relation FILL
            try:
                ir = self.engine.bind(m.group(3), {})['ir']
            except EngineError:
                return None
            parts = ir['single_queries'][0]['parts']
            expressions = (parts[-1].get('projection') or {}).get('expressions') or []
            if any(e.get('k') == 'AGGREGATE_FUNCTION' for e in expressions) or len(parts) != 1:
                continue                        # aggregate FILL
            reading = parts[0].get('reading') or []
            if len(reading) != 1 or reading[0].get('optional') or not expressions:
                return None
            graphs = reading[0].get('graphs') or []
            nodes = {n['uid']: {t.upper() for t in n.get('tables') or []} for g in graphs for n in g.get('nodes') or []}
            rels = [r for g in graphs for r in g.get('rels') or []]
            if any(r.get('recursive') or r.get('direction') != 'SINGLE' for r in rels):
                return None
            key = expressions[0].get('owner') or expressions[0].get('entity')
            if key not in nodes:
                return None
            classes = {n: ts for n, ts in constraints.labels.items() if n not in constraints.typed}
            base = lambda tables: {name for name, ts in classes.items()  # noqa: E731
                                   if tables and tables <= {t.upper() for t in ts}}
            known = {key: base(nodes[key])}
            remaining = list(rels)
            while remaining:
                step = None
                for r in remaining:
                    groups = {d.rel_group.get(t, t).upper() for t in r.get('tables') or []}
                    names = {d.rel_names.get(g, g) for g in groups}
                    if len(names) != 1:
                        return None
                    name = names.pop()
                    if r['src'] in known and r['dst'] not in known:
                        c = constraints.at_most_one_out(name, nodes[r['src']], known[r['src']])
                        total = constraints.at_least_one_out(name, nodes[r['src']], known[r['src']])
                        if c and total:
                            used.add(total)
                            implied = {x.dst for x in constraints.implied_endpoint(name, known[r['src']])}
                            used.update(x for x in constraints.implied_endpoint(name, known[r['src']]))
                            step = (r, r['dst'], base(nodes[r['dst']]) | implied, c)
                            break
                    if r['dst'] in known and r['src'] not in known:
                        c = constraints.at_most_one_in(name, nodes[r['dst']], known[r['dst']])
                        total = constraints.at_least_one_in(name, nodes[r['dst']], known[r['dst']])
                        if c and total:
                            used.add(total)
                            step = (r, r['src'], base(nodes[r['src']]), c)
                            break
                if step is None:
                    return None                 # a relationship not proven functional from the key
                r, node, labels, c = step
                known[node] = labels
                used.add(c)
                remaining.remove(r)
            if set(nodes) - set(known):
                return None
        return {c.describe() for c in used}

    def _path_carrier_fallback(self, cypher, parameters, parameter_types):
        from .path_carriers import substitute
        try:
            text, used, proofs, premises = substitute(self, cypher)
        except (Unsupported, EngineError, ValueError):
            return None
        if text is None:
            return None
        bound = self._binds(text, parameters, parameter_types)
        if not bound:
            return None
        if bound == 'engine_exhausted':
            for proof in proofs:
                proof['neug_bind'] = ('skipped: the NeuG planner exhausted its memory cap on this pattern '
                                      '(README 7.7); converted and schema-checked only')
        inner = self._rewrite_once(text, parameters, parameter_types)
        if inner.rewritten:
            out = inner
            out.route = 'path_carriers:' + (inner.route or '')
        else:
            out = Result('query', cypher=text, rewritten=True, reason='rewritten', route='path_carriers',
                         detail='relation carrier substituted for variable-length paths')
        out.original = cypher
        out.indexes = sorted(set(out.indexes) | set(used))
        out.proofs = proofs + list(out.proofs)
        out.premises = sorted(set(out.premises) | set(premises))
        return out

    def _binds(self, text, parameters, parameter_types):
        """The substituted statement must convert and bind (as is, or with the
        given parameter values inlined, as the specialization stage does)."""
        types = parameter_types if parameter_types is not None else infer_parameter_types(parameters)
        types = self.frontend.parameter_types(types)
        exhausted = False
        for inline in ([None, {k: v for k, v in (parameters or {}).items() if k in types}]
                       if parameters else [None]):
            try:
                internal = self._to_internal(text, inline)
            except (Unsupported, ValueError):
                continue
            rest = {k: t for k, t in types.items() if not inline or k not in inline}
            try:
                self.engine.bind(internal, _used(rest, internal))
                return True
            except EngineError as error:
                if 'engine exited' in str(error):
                    # The process died (address-space cap): restart it, and
                    # record that only conversion and schema checks ran.
                    exhausted = True
                    self._restart_engine()
                continue
        return 'engine_exhausted' if exhausted else False

    def _rewrite_once(self, cypher, parameters=None, parameter_types=None):
        if parameter_types is None:
            parameter_types = infer_parameter_types(parameters)
        parameter_types = self.frontend.parameter_types(parameter_types)
        key = (cypher, json.dumps(parameter_types, sort_keys=True), bool(getattr(self.frontend, 'relax', False)))
        result = self._cached(key, lambda: self._rewrite_query(cypher, parameter_types))
        # The overall reason ranks the parts (an unsplittable part's
        # 'unsupported' outranks another part's 'no_index_selected'), so a
        # part without an index selected is looked for in the detail too.
        retry = result.reason == 'no_index_selected' or result.reason.startswith('engine_error') \
            or 'needs literal' in (result.detail or '') \
            or bool(re.search(r'part \d+: no_index_selected', result.detail or ''))
        # Some QueryParts rewritten, others not: a FILL built for fixed values
        # may still apply to the remaining parts once the values are inlined.
        partial = result.rewritten and bool(
            re.search(r'part \d+: (no_index_selected|engine_error)', result.detail or ''))
        if not parameters or not self.specialize or (not partial and (result.rewritten or not retry)):
            return result
        # FILLs are often built for fixed parameter values (time windows,
        # thresholds), and some parameter uses only bind as literals (string
        # concatenation in duration(), which the internal binder lacks).
        # Retry with the given values inlined; the result is then only valid
        # for these values, so it is cached by value.
        values = {k: v for k, v in parameters.items() if k in parameter_types}
        key = key + (json.dumps(values, sort_keys=True, default=str),)
        specialized = self._cached(key, lambda: self._specialize(cypher, parameter_types, values))
        if specialized is None or (partial and len(specialized.parts or []) <= len(result.parts or [])):
            return result
        return specialized

    def _cached(self, key, compute):
        if key in self._cache:
            self._cache.move_to_end(key)
            return self._cache[key]
        result = compute()
        self._cache[key] = result
        if len(self._cache) > self._cache_size:
            self._cache.popitem(last=False)
        return result

    def _specialize(self, cypher, types, values):
        try:
            names = [n for n in values if internal_literal(values[n]) is not None]
        except ValueError:
            return None
        attempt = lambda inlined: self._rewrite_query(
            cypher, {k: t for k, t in types.items() if k not in inlined},
            {k: values[k] for k in inlined})
        best = attempt(names)
        if not best.rewritten:
            return None
        inlined = list(names)
        for name in names:  # keep every parameter the rewrite does not need
            trial = [n for n in inlined if n != name]
            result = attempt(trial)
            if result.rewritten and result.indexes == best.indexes:
                inlined, best = trial, result
        best.specialized = inlined
        best.detail = (f'valid only for the given values of {", ".join("$" + n for n in inlined)}'
                       if inlined else best.detail)
        return best

    # ------------------------------------------------------- QueryPart scope
    REASON_RANK = ('rewritten', 'verification_mismatch', 'verification_bind_failed',
                   'verification_frontend_failed', 'part_context_changed', 'unsupported', 'printer_error',
                   'no_index_selected', 'not_read_only')

    def _rewrite_query(self, cypher, types, inline=None):
        """Rewrite every QueryPart separately (see queryparts.py) and splice
        the rewritten parts into the original text."""
        from .neo4j import tokenize
        tokens = tokenize(strip_comments(cypher))
        if any(t.kind == 'ident' and t.upper in ('CREATE', 'MERGE', 'SET', 'DELETE', 'DETACH', 'REMOVE', 'FOREACH', 'LOAD')
               and (i == 0 or tokens[i - 1].text != '.') for i, t in enumerate(tokens)):
            return self._rewrite_write_prefix(cypher, types, inline)
        if self.scope == 'query':
            return self._rewrite(cypher, types, inline)
        # CALL remains opaque to the internal frontend. Compile its read-only
        # branches with the imported binding, and splice only verified bodies.
        from .subqueries import rewrite_calls
        call_text, call_indexes, call_notes, call_proofs = rewrite_calls(self, strip_comments(cypher), types, inline)
        source = call_text or cypher
        from .scalar_subqueries import rewrite_scalar_regions
        scalar_text, scalar_indexes, proofs, scalar_notes = rewrite_scalar_regions(
            self, strip_comments(source), types, inline)
        source = scalar_text or source
        # Relationship-carrier existence parts (edge_carriers.py): a separate
        # local rule, used only where RewriterV4 leaves the part unchanged.
        from .edge_carriers import rewrite_parts as carrier_parts
        try:
            overrides, carrier_notes = carrier_parts(self, strip_comments(source), types, inline)
        except (Unsupported, EngineError) as error:
            overrides, carrier_notes = {}, ['carrier existence: ' + str(error)[:200]]
        result = self._rewrite_parts(source, types, inline, overrides)
        if carrier_notes and not result.rewritten:
            result.detail = ' | '.join(filter(None, [result.detail, ' | '.join(carrier_notes)]))
        if call_notes:
            result.detail = ' | '.join(filter(None, [result.detail, 'CALL: ' + ' | '.join(call_notes)]))
        if scalar_notes:
            result.detail = ' | '.join(filter(None, [result.detail, 'expressions: ' + ' | '.join(scalar_notes)]))
        if call_text or scalar_text:
            result.original = cypher
            result.rewritten = True
            result.reason = 'rewritten'
            result.indexes = sorted(set(result.indexes) | set(call_indexes) | set(scalar_indexes))
            result.proofs.extend(call_proofs + proofs)
            routes = (['subqueries'] if call_text else []) + (['expressions'] if scalar_text else [])
            result.route = ':'.join(routes + ([result.route] if result.route else []))
        if len(queryparts.split_parts(strip_comments(cypher)) or []) > 1 and \
                not (call_text or scalar_text):
            # A staged FILL (WITH DISTINCT ... WITH DISTINCT ... aggregate) is a
            # prefix of several QueryParts; no single part can match it, and
            # some proofs span parts (a same-attribute edge subset is proved by
            # constraints of later parts). Offer RewriterV4 the whole statement
            # (the same verification guard applies) when no part was rewritten,
            # or when it reads an index the part-wise result does not: such an
            # index spans parts (e.g. BI4_MESSAGE_COUNT replaces a cross-part
            # OPTIONAL MATCH count and with it the ROOT_POST chain inside).
            whole = self._rewrite(cypher, types, inline)
            if whole.rewritten and (not result.rewritten or set(whole.indexes) - set(result.indexes)):
                whole.route = ':'.join(filter(None, ['whole_query', whole.route]))
                return whole
        return result

    def _rewrite_write_prefix(self, cypher, types, inline=None):
        """MATCH ... WITH ... SET: rewrite the read QueryParts in front of the
        write and keep the write QueryPart unchanged (queryparts.split_write_prefix)."""
        split = queryparts.split_write_prefix(strip_comments(cypher))
        if split is None:
            return self._fallback(cypher, 'not_read_only')
        prefix, tail, outputs = split
        probe_return = 'RETURN ' + ', '.join(outputs)
        result = self._rewrite_query(f'{prefix} {probe_return}', types, inline)
        note = 'write statement: read prefix'
        if not result.rewritten:
            return self._fallback(cypher, result.reason or 'not_read_only',
                                  f'{note} {result.detail}'.strip())
        parts = queryparts.split_parts(strip_comments(result.cypher))
        squash = lambda text: re.sub(r'\s+', ' ', text).strip()  # noqa: E731
        if not parts or squash(parts[-1]) != squash(probe_return):
            return self._fallback(cypher, 'write_prefix_splice_failed',
                                  f'{note}: rewritten prefix changed its final projection')
        result.cypher = ' '.join(parts[:-1]) + '\n' + tail
        result.original = cypher
        result.route = ':'.join(filter(None, ['write_prefix', result.route]))
        result.detail = ' | '.join(filter(None, [note + ' rewritten; write part unchanged', result.detail]))
        return result

    def _bind_prefix(self, source, types, inline=None):
        """Bind the actual input schema; opaque type probes never reach output."""
        def bind_columns(text):
            internal = self._to_internal(text, inline)
            return self.engine.bind(internal, _used(types, internal))['columns']
        try:
            internal = self._to_internal(source, inline)
            return self.engine.bind(internal, _used(types, internal))
        except (Unsupported, EngineError) as error:
            if not self.profile.semantics.procedures or isinstance(error, EngineError) and not neug_rejects(error):
                raise
        typed = queryparts.type_probe_prefix(source, self.frontend, self.profile.dialect, bind_columns)
        internal = self._to_internal(typed, inline)
        return self.engine.bind(internal, _used(types, internal))

    def _rewrite_parts(self, cypher, types, inline=None, overrides=None):
        parts = queryparts.split_parts(strip_comments(cypher))
        if parts is None or len(parts) == 1:
            return self._rewrite(cypher, types, inline)
        new, notes, indexes, rewritten, results, proofs = list(parts), [], set(), [], [], []
        premises = set()
        for i, part in enumerate(parts):
            if not queryparts.has_match(part):
                continue
            result = self._rewrite_part(parts, i, types, inline)
            results.append(result)
            if not result.rewritten and overrides and i in overrides:
                text, used, proof = overrides[i]
                new[i] = text
                indexes.update(used)
                proofs.append(proof)
                rewritten.append(i + 1)
                continue
            if not result.rewritten:
                notes.append(f'part {i + 1}: {result.reason} {result.detail[:200]}'.strip())
                continue
            new[i] = result.part_text
            indexes.update(result.indexes)
            premises.update(result.premises)
            proofs.extend(result.proofs)
            rewritten.append(i + 1)
        if not rewritten:
            best = min(results, key=self._rank) if results else None
            reason = best.reason if best else 'no_index_selected'
            return self._fallback(cypher, reason, ' | '.join(notes), columns=best.columns if best else [])
        text = ' '.join(new)
        return Result('query', cypher=text, original=cypher, rewritten=True, reason='rewritten',
                      detail=' | '.join(notes), indexes=sorted(indexes), parts=rewritten,
                      route='parts:' + ','.join(map(str, rewritten)), proofs=proofs, premises=sorted(premises))

    def _label_untyped_nodes(self, columns, names, part):
        """A node column the binder types without tables (e.g. UNWIND
        nodes(path)) gets the tables of the labels its own QueryPart filters
        it by in a mandatory MATCH (queryparts.mandatory_node_labels)."""
        out = []
        for (bound, type_text), name in zip(columns, names):
            if type_text == 'NODE':
                labels = queryparts.mandatory_node_labels(part, name)
                typed = getattr(self.frontend, 'typed', {}) or {}
                if labels and not any(label in typed for label in labels):
                    tables_for = getattr(self.frontend, '_tables_for', None)
                    try:
                        tables = sorted(tables_for(labels)[0]) if tables_for else labels
                    except Unsupported:
                        tables = []
                    if tables:
                        type_text = f"NODE(LABELS({','.join(tables)}))"
            out.append([bound, type_text])
        return out

    def _rank(self, result):
        reason = result.reason.split(':')[0]
        return self.REASON_RANK.index(reason) if reason in self.REASON_RANK else len(self.REASON_RANK)

    def _rewrite_part(self, parts, i, types, inline):
        """Probe = stub(S_{i-1}) + part i + RETURN outputs; keep part i only."""
        from .neo4j import tokenize
        from .syntax import parameter_names
        last = i == len(parts) - 1
        outputs = None if last else queryparts.projection_outputs(parts[i])
        if not last and outputs is None:
            return self._fallback(parts[i], 'unsupported', 'projection outputs')
        stub, stub_types = '', {}
        if i > 0:
            names = queryparts.projection_outputs(parts[i - 1])
            prefix = ' '.join(parts[:i]) + ' RETURN ' + ', '.join(names or [])
            try:
                if not names:
                    raise Unsupported('projection outputs of the previous part')
                try:
                    columns = self._bind_prefix(prefix, types, inline)['columns']
                except Unsupported as error:
                    raise Unsupported(f'an earlier QueryPart is not convertible: {error}') from None
                except EngineError as error:
                    if not neug_rejects(error):
                        raise
                    raise Unsupported('an earlier QueryPart is not convertible: NeuG: '
                                      + error.response.get('error', '')) from None
                columns = self._label_untyped_nodes(columns, names, parts[i - 1])
                reserved = set(types) | set(inline or {}) | parameter_names(tokenize(parts[i]))
                stub, stub_types = queryparts.stub(columns, self.profile.dialect, names, reserved)
            except (Unsupported, EngineError) as error:
                detail = error.response.get('error', '') if isinstance(error, EngineError) else str(error)
                if isinstance(error, Unsupported) and 'not convertible' not in detail:
                    detail = f'input of this QueryPart cannot be stubbed: {detail}'
                return self._fallback(parts[i], 'part_input_unavailable', detail[:300])
        tail = '' if last else ' RETURN ' + ', '.join(outputs)
        probe = (stub + ' ' if stub else '') + parts[i] + tail
        probe_types = _used({**types, **stub_types}, probe)
        result = self._rewrite(probe, probe_types, inline)
        if not result.rewritten:
            return result
        printed = getattr(result, 'printed_parts', [])
        head, end = (1 if stub else 0), (0 if last else 1)
        if len(printed) <= head + end:
            return self._fallback(parts[i], 'part_context_changed', 'rewritten probe lost its part')
        # The stub and the trailing RETURN are context, not part of the rewrite:
        # they must print exactly as the probe without indexes does.
        def print_baseline():
            internal = self._to_internal(probe, inline)
            return self.printer.print(self.engine.bind(internal, probe_types)['ir']).parts
        try:
            baseline = print_baseline()
        except (Unsupported, EngineError, KeyError, TypeError, IndexError) as error:
            # Only the stub and the tail are compared below; the relax stage
            # changes neither, but may give the body a form the target
            # dialect cannot print (e.g. a re-anchored root path).  Print the
            # baseline from the ordinary translation then.
            baseline = None
            if getattr(self.frontend, 'relax', False):
                self.frontend.relax = False
                try:
                    baseline = print_baseline()
                except (Unsupported, EngineError, KeyError, TypeError, IndexError):
                    baseline = None
                finally:
                    self.frontend.relax = True
            if baseline is None:
                return self._fallback(parts[i], 'part_context_changed', f'baseline probe: {error}'[:300])
        lead = ''
        if head and printed[0] != baseline[0]:
            # A pattern fully covered by the index and anchored on input
            # variables leaves only a filter on the input rows (e.g. the
            # existence test `x.iv_count <> 0`); RewriterV4 attaches it to the
            # stub's WITH.  It filters part i's input, so it moves into part i.
            extra = printed[0][len(baseline[0]):] if printed[0].startswith(baseline[0]) else None
            if not extra or not extra.startswith(' WHERE ') or ' WHERE ' in baseline[0].split(' WITH ')[-1]:
                return self._fallback(parts[i], 'part_context_changed', f'stub changed: {printed[0]}')
            d = self.profile.dialect
            lead = 'WITH ' + ', '.join(d.ident(n) for n in queryparts.projection_outputs(parts[i - 1])) + extra
        if end and printed[-1] != baseline[-1]:
            return self._fallback(parts[i], 'part_context_changed', f'tail changed: {printed[-1]}')
        result.part_text = ' '.join(([lead] if lead else []) + printed[head:len(printed) - end])
        if parameter_names(tokenize(result.part_text)) & set(stub_types):
            return self._fallback(parts[i], 'part_context_changed', 'stub parameter in the rewritten part')
        return result

    def _to_internal(self, cypher, inline=None):
        """Dialect conversion: target Cypher -> internal Cypher that NeuG can
        bind, or Unsupported.  Parameters to specialize are inlined (and
        constant string concatenations folded) before the NeuG surface check,
        so e.g. duration({hours: $delta}) converts once $delta is a literal."""
        from .normalize import fold_constants, normalize_temporal_comparisons
        from .surface import check
        try:
            internal = self.frontend.to_internal(cypher)
        except Unsupported as error:
            # A parameter the frontend can only translate as a value (a regex
            # of =~): inline the values being specialized in the source text.
            if not inline or 'needs literal' not in str(error):
                raise
            internal = self.frontend.to_internal(inline_parameters(cypher, inline))
        if inline:
            internal = inline_parameters(internal, inline)
        internal = normalize_temporal_comparisons(fold_constants(internal))
        # OPTIONAL MATCH ... WHERE v IN list: an UNWIND anchor the NeuG
        # planner can evaluate (optional_membership.py)
        from .optional_membership import unwind_membership
        internal = unwind_membership(internal)
        check(internal, self.schema)
        return internal

    def _fallback(self, cypher, reason, detail='', **extra):
        return Result('query', cypher=cypher, original=cypher, reason=reason, detail=detail, **extra)

    def _rewrite(self, cypher, types, inline=None):
        try:
            internal = self._to_internal(cypher, inline)
        except Unsupported as error:
            return self._fallback(cypher, 'frontend_unsupported', str(error))
        result = self._rewrite_internal(cypher, internal, types, inline)
        # Equivalent statements a rule can rewrite further; each is kept when
        # it reads more indexes than the best so far.
        #  - product_factoring.py: aggregates over a product of independent
        #    arms, one stage per arm, where a per-anchor index replaces it.
        #  - uncorrelated_counts.py: uncorrelated COUNT/EXISTS subqueries as
        #    leading global count stages carried as constants.
        #  - undirected_split.py: a global count over an undirected
        #    relationship as its two directed counts, each reading its
        #    direction's carrier without a run-time stored-direction test.
        from .undirected_split import split
        from .uncorrelated_counts import hoist
        alternatives = [
            ('product_factoring', lambda: self._factored(internal, types),
             ['independent_arms', 'global_count_sum', 'relationship_inequality_diagonal']),
            ('undirected_split', lambda: split(internal),
             ['global_count', 'orientations_partition_undirected_rows']),
            ('uncorrelated_counts', lambda: hoist(internal, self.schema),
             ['uncorrelated_subquery', 'single_row_stages', 'constant_carry']),
        ]
        for rule, make, checks in alternatives:
            text = make()
            if text is None:
                continue
            alternative = self._rewrite_internal(cypher, text, types, inline)
            if alternative.rewritten and (not result.rewritten or set(alternative.indexes) > set(result.indexes)):
                alternative.route = ':'.join(filter(None, [rule, alternative.route]))
                alternative.proofs = list(alternative.proofs or []) + [dict(
                    rule=rule, indexes=alternative.indexes, checks=checks)]
                result = alternative
        return result

    def _factored(self, internal, types):
        from .product_factoring import factor
        try:
            ir = self.engine.bind(internal, _used(types, internal))['ir']
            return factor(ir)
        except (Unsupported, EngineError, KeyError, TypeError, IndexError):
            return None

    def _rewrite_internal(self, cypher, internal, types, inline=None):
        try:
            response = self.engine.rewrite(internal, types)
        except EngineError as error:
            if 'unordered_map::at' in str(error) and not getattr(self, '_isolating', False):
                # Some overlapping aggregate candidates fail inside NeuG's
                # combined catalog. Retry each catalog independently, keeping
                # the same printer and verification guard.
                original_engine = self.engine
                self._isolating = True
                try:
                    for name, fills in self.fills.items():
                        isolated = Engine(*self._engine_args)
                        try:
                            isolated.load(self.schema.to_yaml(), self.stats)
                            isolated.register(name, fills)
                            self.engine = isolated
                            result = self._rewrite(cypher, types, inline)
                            if result.rewritten:
                                result.route = 'isolated:' + name
                                return result
                        except EngineError:
                            pass
                        finally:
                            self.engine = original_engine
                            isolated.close()
                finally:
                    self._isolating = False
            if neug_rejects(error):
                return self._fallback(cypher, 'frontend_unsupported', 'NeuG: ' + error.response.get('error', '')[:300])
            return self._fallback(cypher, f'engine_error:{error.stage}', error.response.get('error', ''))
        common = dict(columns=response.get('columns', []))
        if not response.get('read_only'):
            return self._fallback(cypher, 'not_read_only', **common)
        online = set(response.get('online_entries') or [])
        if response.get('changed') and online and online == set(response.get('index_entries') or []) \
                and self.profile.dialect.name == 'neug':
            # Every index the selected statement reads replaces a WSHORTEST
            # weight (or recursive predicate) by stored columns of the relaxed
            # edge. NeuG Cypher can spell such a weight only as pattern_agg,
            # and NeuG's binder performs exactly this replacement when it binds
            # the statement below (the trace of that bind is the proof), so
            # the NeuG output is this text, run against the indexed catalog.
            names = {e['name']: e['candidate'] for e in self.engine.indexes()['indexes']}
            used = sorted({names.get(n, n) for n in online})
            result = Result('query', cypher=internal, original=cypher, rewritten=True, reason='rewritten',
                            indexes=used, route='neug_online', columns=response.get('columns', []),
                            detail='NeuG reads the index while binding this text (online WSHORTEST weight)')
            result.printed_parts = queryparts.split_parts(internal) or [internal]
            return result
        if response.get('changed'):
            selected = response['ir']
            used = self._carriers_read(selected)
            common.update(indexes=used, route=response.get('route', ''))
        else:
            from .pair_aggregates import rewrite as rewrite_pair_aggregates
            pair = rewrite_pair_aggregates(self, internal, types)
            if pair is not None:
                selected, used, premises = pair
                common.update(indexes=used, route='pair_aggregates', premises=premises,
                              proofs=[dict(rule='pair_aggregates', indexes=used, checks=[
                                  'ordered_primary_keys', 'symmetric_or_complementary_witnesses',
                                  'preserved_grouping', 'group_presence'])])
            else:
                from .rel_projections import rewrite as rewrite_rel_projections
                projection = rewrite_rel_projections(self, internal, types)
                if projection is None:
                    return self._fallback(cypher, 'no_index_selected', **common)
                selected, used, premise = projection
                common.update(indexes=used, route='rel_projections', premises=[premise],
                              proofs=[dict(rule='rel_projections', indexes=used, checks=[
                                  'total_directed_scan', 'ordered_primary_keys', 'exact_scalar_expression'])])
        if not used:
            # RewriterV4 also normalises statements; without an index read a
            # re-printed query has no benefit, so keep the user's text.
            return self._fallback(cypher, 'no_index_selected', 'statement changed without reading an index',
                                  **common)
        try:
            printer = (Printer(self.profile.dialect, explicit_ids=True)
                       if common.get('route') == 'pair_aggregates' else self.printer)
            printed = printer.print(selected, output_columns=response.get('columns'))
        except Unsupported as error:
            return self._fallback(cypher, 'unsupported', str(error), **common)
        except (KeyError, TypeError, IndexError) as error:
            return self._fallback(cypher, 'printer_error', repr(error), **common)
        if self.verify:
            problem = self._verify(printed, selected, types, response.get('columns'))
            if problem:
                return self._fallback(cypher, problem[0], f'{problem[1]} | printed: {printed.cypher}', **common)
        result = Result('query', cypher=printed.cypher, original=cypher, rewritten=True, reason='rewritten', **common)
        result.printed_parts = printed.parts
        return result

    def _carriers_read(self, ir):
        """Index candidates whose physical carriers (FILL target columns or
        derived relationship tables) the selected statement reads."""
        columns, relations = {}, {}
        for entry in self.engine.indexes()['indexes']:
            table = entry['target_table'].upper()
            if entry['target_columns']:
                for column in entry['target_columns']:
                    columns.setdefault((table, column), set()).add(entry['candidate'])
            else:
                relations.setdefault(table, set()).add(entry['candidate'])
        entity_tables, used = {}, set()

        def collect(value):
            if isinstance(value, dict):
                if value.get('kind') in ('NODE', 'REL') and 'tables' in value:
                    groups = {self.profile.dialect.rel_group.get(t, t).upper() for t in value['tables']}
                    entity_tables.setdefault(value['uid'], set()).update(groups)
                for child in value.values():
                    collect(child)
            elif isinstance(value, list):
                for child in value:
                    collect(child)

        def scan(value):
            if isinstance(value, dict):
                if value.get('k') == 'PROPERTY':
                    for table in entity_tables.get(value.get('owner'), ()):
                        used.update(columns.get((table, value.get('property')), ()))
                if value.get('kind') == 'REL':
                    for table in entity_tables.get(value['uid'], ()):
                        used.update(relations.get(table, ()))
                for child in value.values():
                    scan(child)
            elif isinstance(value, list):
                for child in value:
                    scan(child)
        collect(ir)
        scan(ir)
        return sorted(used)

    def _verify(self, printed, selected, types, columns):
        try:
            internal = self._to_internal(printed.cypher)
            rebound = self.engine.bind(internal, types)
        except Unsupported as error:
            return 'verification_frontend_failed', str(error)
        except EngineError as error:
            return 'verification_bind_failed', error.response.get('error', '')
        pairs = rel_pairs_of(self.schema)
        if printed.restored_names:
            # The printer aliased un-aliased final items to the original
            # column names (Printer.print output_columns): the same IR with
            # those names, which the output column check below confirms.
            import copy
            selected = copy.deepcopy(selected)
            names = selected['single_queries'][0]['parts'][-1]['projection']['names']
            for position, name in printed.restored_names.items():
                names[position] = name
        if getattr(printed, 'generated_names', None):
            # The printer named the items of binder-synthesised WITHs that had
            # none: the same IR with those names.
            import copy
            selected = copy.deepcopy(selected)
            for (single, part), names in printed.generated_names.items():
                selected['single_queries'][single]['parts'][part]['projection']['names'] = list(names)
        expected = canonical(selected, printed.entity_names, pairs)
        actual = canonical(rebound['ir'], raw_names(rebound['ir']), pairs)
        difference = first_difference(expected, actual)
        if difference:
            return 'verification_mismatch', difference
        if _columns(rebound.get('columns')) != _columns(columns):
            return 'verification_mismatch', f"columns {rebound.get('columns')} != {columns}"
        return None


# Backwards-compatible name used by the M1 tests and docs.
IndexRewriter = IndexMiddleware
