#!/usr/bin/env python3
"""
Generate JSON Schema and TypeScript types from Wire system contract ABIs.

Gathers all sysio.*.abi files from <build-dir>/contracts/ and produces:
  - <output-dir>/schema/system-contracts.schema.json
  - <output-dir>/typescript/SysioContractTypes.ts

Type names are always PascalCase (e.g., SysioWrapTransactionHeaderType).
Member names follow the --style flag: snake_case (default) or camelCase.
"""
from __future__ import annotations

import json
import os
import re
import sys
from pathlib import Path

# ---------------------------------------------------------------------------
# Naming helpers
# ---------------------------------------------------------------------------

def to_pascal(s: str) -> str:
    """Convert 'sysio.wrap', 'transaction_header', 'activateroa' to PascalCase."""
    s = re.sub(r'[._]', ' ', s)
    return ''.join(word.capitalize() for word in s.split())


def snake_to_camel(name: str) -> str:
    """Convert snake_case to camelCase."""
    parts = name.split('_')
    return parts[0] + ''.join(p.capitalize() for p in parts[1:])


def convert_member(name: str, style: str) -> str:
    """Convert a member name to the target style."""
    if style == 'camel':
        return snake_to_camel(name)
    return name  # snake_case is the ABI default


def member_variants(name: str, style: str) -> list[str]:
    """Return the list of member names to emit for a field.

    For 'both', returns [snake, camel] deduplicated (single-word names
    like 'ref' produce the same string for both styles).
    """
    if style == 'both':
        snake = name
        camel = snake_to_camel(name)
        if snake == camel:
            return [snake]
        return [snake, camel]
    return [convert_member(name, style)]


# Contracts whose deploy account differs from `sysio.<short>`.
# system + bios both deploy onto the privileged `sysio` account.
DEPLOY_ACCOUNT_OVERRIDES = {'system': 'sysio', 'bios': 'sysio'}


def short_contract_name(contract_name: str) -> str:
    """'sysio.epoch' -> 'epoch'; 'sysio.system' -> 'system'."""
    return contract_name.split('.', 1)[1] if '.' in contract_name else contract_name


def emit_contract_interface(abi: dict, contract_name: str, contract_prefix: str) -> list[str]:
    """Emit `export interface Sysio<Pascal>Contract { actions; tables }`.

    actions: action-name -> its `Action` struct interface (struct name == action name).
    tables:  table-name  -> its row-struct `Type` interface (row struct == table['type']).
    """
    lines = [
        f'/** {contract_name} - action + table surface for the typed contract client. */',
        f'export interface {contract_prefix}Contract {{',
        '  actions: {',
    ]
    for action in abi.get('actions', []):
        action_ts = contract_prefix + to_pascal(action['name']) + 'Action'
        lines.append(f'    {action["name"]}: {action_ts}')
    lines.append('  }')
    lines.append('  tables: {')
    for table in abi.get('tables', []):
        row_ts = contract_prefix + to_pascal(table['type']) + 'Type'
        lines.append(f'    {table["name"]}: {row_ts}')
    lines.append('  }')
    lines.append('}')
    lines.append('')
    return lines


# ---------------------------------------------------------------------------
# ABI type → JSON Schema
# ---------------------------------------------------------------------------

PRIMITIVE_SCHEMA = {
    'bool': {'type': 'boolean'},
    'int8': {'type': 'integer'}, 'uint8': {'type': 'integer'},
    'int16': {'type': 'integer'}, 'uint16': {'type': 'integer'},
    'int32': {'type': 'integer'}, 'uint32': {'type': 'integer'},
    # Mirrors PRIMITIVE_TS: int64-class values exceed 2^53 on the wire, so the
    # chain returns (and accepts) a decimal-string form for large magnitudes.
    # `pattern` constrains only the string alternative.
    'int64': {'type': ['integer', 'string'], 'pattern': '^-?[0-9]+$'},
    'uint64': {'type': ['integer', 'string'], 'pattern': '^[0-9]+$'},
    'int128': {'type': 'string'}, 'uint128': {'type': 'string'},
    'float32': {'type': 'number'}, 'float64': {'type': 'number'}, 'float128': {'type': 'string'},
    'name': {'type': 'string', 'pattern': '^[a-z1-5.]{1,13}$'},
    # slug_name is an abi_serializer builtin whose JSON carrier is its canonical
    # spelling — up to 8 symbols over [A-Z0-9_], with "" the zero sentinel. The
    # entry must precede the structs lookup: a legacy or deployed ABI can still ship a
    # `slug_name` struct_def, and without this the field would resolve to that
    # `{value: uint64}` shape. Current ABIs emit no such struct, so it would be
    # `unknown` instead -- wrong either way.
    # A code must START with a letter, so the pattern is NOT [A-Z0-9_]{0,8}: that
    # would accept "7" and "_LEAD", which fc::slug_name now rejects, leaving the
    # generated schema disagreeing with the ABI serializer. The outer group is
    # optional so the empty string — the zero sentinel — still validates.
    'slug_name': {'type': 'string', 'pattern': '^(?:[A-Z][A-Z0-9_]{0,7})?$'},
    'string': {'type': 'string'},
    'bytes': {'type': 'string', 'description': 'hex-encoded bytes'},
    'checksum256': {'type': 'string', 'pattern': '^[a-f0-9]{64}$'},
    'checksum160': {'type': 'string'}, 'checksum512': {'type': 'string'},
    'public_key': {'type': 'string'}, 'signature': {'type': 'string'},
    'symbol': {'type': 'string'}, 'symbol_code': {'type': 'string'},
    'asset': {'type': 'string', 'pattern': r'^-?[0-9]+\.[0-9]+ [A-Z]+$'},
    'extended_asset': {'type': 'object'},
    'time_point': {'type': 'string', 'format': 'date-time'},
    'time_point_sec': {'type': 'string', 'format': 'date-time'},
    'block_timestamp_type': {'type': 'string'},
    'varuint32': {'type': 'integer'}, 'varint32': {'type': 'integer'},
}


def resolve_type(abi_type: str, type_aliases: dict) -> str:
    """Resolve type aliases, refusing an alias chain that loops."""
    seen: list[str] = []
    while abi_type in type_aliases:
        if abi_type in seen:
            raise ValueError(f"type alias chain {' -> '.join(seen + [abi_type])} loops")
        seen.append(abi_type)
        abi_type = type_aliases[abi_type]
    return abi_type


def abi_type_to_schema(abi_type: str, structs_map: dict, type_aliases: dict,
                       enums_map: dict | None = None) -> dict:
    """Map an ABI type to a JSON Schema fragment."""
    abi_type = resolve_type(abi_type, type_aliases)
    if abi_type.endswith('$'):
        # ABI binary extensions are encoded exactly like their inner type when
        # present; the containing field's required/optional status is handled
        # by generate() below.
        return abi_type_to_schema(abi_type[:-1], structs_map, type_aliases, enums_map)
    if abi_type.endswith('[]'):
        return {'type': 'array', 'items': abi_type_to_schema(abi_type[:-2], structs_map, type_aliases, enums_map)}
    if abi_type.endswith('?'):
        return {'oneOf': [abi_type_to_schema(abi_type[:-1], structs_map, type_aliases, enums_map), {'type': 'null'}]}
    if abi_type in PRIMITIVE_SCHEMA:
        return dict(PRIMITIVE_SCHEMA[abi_type])
    if enums_map and abi_type in enums_map:
        return {'$ref': f'#/definitions/enum::{abi_type}'}
    if abi_type in structs_map:
        return {'$ref': f'#/definitions/{abi_type}'}
    return {'type': 'string', 'description': f'ABI type: {abi_type}'}


# ---------------------------------------------------------------------------
# ABI type → TypeScript
# ---------------------------------------------------------------------------

PRIMITIVE_TS = {
    'bool': 'boolean',
    'int8': 'number', 'uint8': 'number', 'int16': 'number', 'uint16': 'number',
    'int32': 'number', 'uint32': 'number',
    # int64-class values exceed Number.MAX_SAFE_INTEGER on the wire; the chain
    # RPC accepts either form, so consumers may pass a decimal string for
    # magnitudes past 2^53 (the wire truth) without casting.
    'int64': 'number | string', 'uint64': 'number | string',
    'int128': 'string', 'uint128': 'string',
    'float32': 'number', 'float64': 'number', 'float128': 'string',
    'name': 'string', 'slug_name': 'string', 'string': 'string', 'bytes': 'string',
    'checksum256': 'string', 'checksum160': 'string', 'checksum512': 'string',
    'public_key': 'string', 'signature': 'string',
    'symbol': 'string', 'symbol_code': 'string',
    'asset': 'string', 'extended_asset': 'ExtendedAsset',
    'time_point': 'string', 'time_point_sec': 'string',
    'block_timestamp_type': 'string',
    'varuint32': 'number', 'varint32': 'number',
}


def abi_type_to_ts(abi_type: str, structs_map: dict, type_aliases: dict,
                   contract_prefix: str, enums_map: dict | None = None) -> str:
    """Map an ABI type to a TypeScript type string.

    Enum-typed fields emit the WIRE-SPELLING UNION ``Enum | keyof typeof Enum``:
    the ABI accepts (and table reads return) the proto member NAME spelling as
    well as the numeric value, so the generated type admits both — consumers
    assign ``SysioXChainkind.CHAIN_KIND_EVM`` or its ``"CHAIN_KIND_EVM"``
    spelling without casts (see enums-are-first-class).
    """
    abi_type = resolve_type(abi_type, type_aliases)
    if abi_type.endswith('$'):
        return abi_type_to_ts(abi_type[:-1], structs_map, type_aliases, contract_prefix, enums_map)
    if abi_type.endswith('[]'):
        inner = abi_type_to_ts(abi_type[:-2], structs_map, type_aliases, contract_prefix, enums_map)
        # A union inner type must parenthesize: `(A | B)[]`, not `A | B[]`.
        return (f'({inner})[]' if '|' in inner else inner + '[]')
    if abi_type.endswith('?'):
        return abi_type_to_ts(abi_type[:-1], structs_map, type_aliases, contract_prefix, enums_map) + ' | null'
    if abi_type in PRIMITIVE_TS:
        return PRIMITIVE_TS[abi_type]
    if enums_map and abi_type in enums_map:
        enum_base = abi_type[:-2] if abi_type.endswith('_t') else abi_type
        enum_name = contract_prefix + to_pascal(enum_base) + ('Type' if abi_type.endswith('_t') else '')
        return f'{enum_name} | keyof typeof {enum_name}'
    if abi_type in structs_map:
        return contract_prefix + to_pascal(abi_type) + 'Type'
    return 'unknown'


# ---------------------------------------------------------------------------
# ABI bool fields → runtime row descriptors
# ---------------------------------------------------------------------------

# abi_serializer packs an ABI `bool` as a uint8, so a JSON table row carries
# 0/1 where the generated interfaces declare `boolean`. Each table's row
# descriptor locates those values for the typed client to convert.
BOOLEAN_DESCRIPTOR_KIND = 'SysioBooleanDescriptorKind'
BOOLEAN_KIND = 'boolean'
ARRAY_KIND = 'array'
STRUCT_KIND = 'struct'

TS_IDENTIFIER = re.compile(r'^[A-Za-z_$][A-Za-z0-9_$]*$')

# An ABI array, `T[]` or fixed-size `T[N]`; abi_serializer decodes both to a JSON array.
ARRAY_TYPE = re.compile(r'^(?P<element>.+)\[(?P<length>[0-9]*)\]$')


def array_element_type(abi_type: str) -> str | None:
    """Return the element type of an ABI array type, or None when `abi_type` is not an array."""
    array = ARRAY_TYPE.match(abi_type)
    return array.group('element') if array else None


def is_zero_length_array(abi_type: str) -> bool:
    """Return whether `abi_type` is a fixed-size array `T[0]`, which abi_serializer always decodes to `[]`."""
    array = ARRAY_TYPE.match(abi_type)
    return array is not None and array.group('length') != '' and int(array.group('length')) == 0


def struct_fields(struct_name: str, structs_map: dict, type_aliases: dict) -> list[dict]:
    """Return a struct's fields in JSON row order: base struct fields first, as abi_serializer emits them."""
    chain = [struct_name]
    base = resolve_type(structs_map[struct_name].get('base', ''), type_aliases)
    while base:
        if base in chain:
            raise ValueError(f'ABI struct {struct_name} has a circular base: {" -> ".join(chain + [base])}')
        if base not in structs_map:
            raise ValueError(f'ABI struct {chain[-1]} has base {base}, which is not a struct')
        chain.append(base)
        base = resolve_type(structs_map[base].get('base', ''), type_aliases)
    return [field for name in reversed(chain) for field in structs_map[name].get('fields', [])]


def visible_field_types(struct_name: str, structs_map: dict, type_aliases: dict) -> dict[str, list[str]]:
    """Map each field name of a struct's JSON row to the types of the declarations whose value it can carry.

    abi_serializer emits every decoded field, base struct fields first, and a JSON parser keeps a repeated
    name's last value. A decoded row holds every field up to its last required field; only the binary
    extension (`$`) fields after it can be absent. So a declaration up to that field shadows the earlier
    declarations of its name, and a declaration after it leaves them possible.
    """
    fields = struct_fields(struct_name, structs_map, type_aliases)
    last_required = max((index for index, field in enumerate(fields)
                         if not resolve_type(field['type'], type_aliases).endswith('$')), default=-1)
    visible: dict[str, list[str]] = {}
    for index, field in enumerate(fields):
        if index <= last_required:
            visible[field['name']] = [field['type']]
        else:
            visible.setdefault(field['name'], []).append(field['type'])
    return visible


def holds_bool(abi_type: str, structs_map: dict, type_aliases: dict, variants_map: dict,
               covered: tuple[str, ...] = ()) -> bool:
    """Return whether a value of `abi_type` can hold an ABI `bool` in any field, element or variant alternative.

    Struct fields are inspected through visible_field_types. References to the `covered` types are
    skipped; the caller inspects those itself.
    """
    pending = [abi_type]
    seen: set[str] = set(covered)
    while pending:
        current = resolve_type(pending.pop(), type_aliases)
        if current in seen or is_zero_length_array(current):
            continue
        seen.add(current)
        if current.endswith(('$', '?')):
            pending.append(current[:-1])
        elif (element := array_element_type(current)) is not None:
            pending.append(element)
        elif current == 'bool':
            return True
        elif current in variants_map:
            pending.extend(variants_map[current].get('types', []))
        elif current in structs_map:
            pending.extend(field_type for types in visible_field_types(current, structs_map, type_aliases).values()
                           for field_type in types)
    return False


def boolean_descriptor(abi_type: str, structs_map: dict, type_aliases: dict, variants_map: dict,
                       visiting: tuple[str, ...] = ()) -> dict | None:
    """Describe where ABI `bool` values sit inside a value of `abi_type`.

    Returns None when the type holds no `bool`. Optional (`?`) and binary
    extension (`$`) types are described by their inner type, because the typed
    client passes null and absent values through unchanged. Struct fields are
    keyed by ABI field name, which the node's JSON uses whatever the --style
    flag, and include the base struct's fields, which every row carries. Only
    the declarations visible_field_types finds a row can carry are inspected.

    Raises ValueError where a descriptor would leave a `bool` unconverted: a
    variant alternative that holds one, since descriptors do not cover
    variants; a recursive struct that holds one, which has no finite
    descriptor; and a binary extension field whose absence would expose a
    same-named earlier field with different `bool` content.
    """
    abi_type = resolve_type(abi_type, type_aliases)
    if abi_type.endswith(('$', '?')):
        return boolean_descriptor(abi_type[:-1], structs_map, type_aliases, variants_map, visiting)
    if is_zero_length_array(abi_type):
        return None
    if (element := array_element_type(abi_type)) is not None:
        items = boolean_descriptor(element, structs_map, type_aliases, variants_map, visiting)
        return None if items is None else {'kind': ARRAY_KIND, 'items': items}
    if abi_type == 'bool':
        return {'kind': BOOLEAN_KIND}
    if abi_type in variants_map:
        for alternative in variants_map[abi_type].get('types', []):
            if holds_bool(alternative, structs_map, type_aliases, variants_map, (abi_type,)):
                raise ValueError(f'ABI variant {abi_type} alternative {alternative} holds a bool; '
                                 'table row descriptors do not describe variants')
        return None
    if abi_type not in structs_map:
        return None
    if abi_type in visiting:
        if holds_bool(abi_type, structs_map, type_aliases, variants_map):
            raise ValueError(f'ABI struct {abi_type} is recursive and holds a bool: '
                             f'{" -> ".join(visiting + (abi_type,))}')
        return None

    fields: dict = {}
    for name, types in visible_field_types(abi_type, structs_map, type_aliases).items():
        descriptors = [boolean_descriptor(field_type, structs_map, type_aliases, variants_map, visiting + (abi_type,))
                       for field_type in types]
        if any(descriptor != descriptors[-1] for descriptor in descriptors[:-1]):
            raise ValueError(f'ABI struct {abi_type} binary extension field {name} redeclares a field '
                             'with different bool content, which an absent extension leaves in the row')
        if descriptors[-1] is not None:
            fields[name] = descriptors[-1]
    return {'kind': STRUCT_KIND, 'fields': fields} if fields else None


def table_boolean_descriptors(abi: dict, structs_map: dict, type_aliases: dict, variants_map: dict) -> dict:
    """Map each table whose row type holds an ABI `bool` to that row's struct descriptor."""
    descriptors = {}
    for table in abi.get('tables', []):
        descriptor = boolean_descriptor(table['type'], structs_map, type_aliases, variants_map)
        if descriptor is None:
            continue
        if descriptor['kind'] != STRUCT_KIND:
            raise ValueError(f'table {table["name"]} row type {table["type"]} is not a struct')
        descriptors[table['name']] = descriptor
    return descriptors


def ts_property_key(name: str) -> str:
    """Emit `name` as an object-literal key, quoting it when it is not an identifier."""
    return name if TS_IDENTIFIER.match(name) else json.dumps(name)


def emit_boolean_descriptor(descriptor: dict) -> str:
    """Emit one descriptor as a TypeScript object literal."""
    kind = descriptor['kind']
    if kind == BOOLEAN_KIND:
        return f'{{ kind: {BOOLEAN_DESCRIPTOR_KIND}.{BOOLEAN_KIND} }}'
    if kind == ARRAY_KIND:
        return f'{{ kind: {BOOLEAN_DESCRIPTOR_KIND}.{ARRAY_KIND}, items: {emit_boolean_descriptor(descriptor["items"])} }}'
    fields = ', '.join(f'{ts_property_key(name)}: {emit_boolean_descriptor(field)}'
                       for name, field in descriptor['fields'].items())
    return f'{{ kind: {BOOLEAN_DESCRIPTOR_KIND}.{STRUCT_KIND}, fields: {{ {fields} }} }}'


def emit_table_boolean_descriptors(descriptors: dict) -> str:
    """Emit a contract's table -> row descriptor map as a TypeScript object literal."""
    entries = ', '.join(f'{ts_property_key(table)}: {emit_boolean_descriptor(descriptor)}'
                        for table, descriptor in descriptors.items())
    return f'{{ {entries} }}' if entries else '{}'


BOOLEAN_DESCRIPTOR_TYPES = [
    '/** Kind of value a {@link SysioBooleanDescriptor} describes. */',
    f'export enum {BOOLEAN_DESCRIPTOR_KIND} {{',
    '  /** An ABI `bool`. */',
    f'  {BOOLEAN_KIND} = "{BOOLEAN_KIND}",',
    '  /** An ABI array whose elements hold `bool` values. */',
    f'  {ARRAY_KIND} = "{ARRAY_KIND}",',
    '  /** An ABI struct whose fields hold `bool` values. */',
    f'  {STRUCT_KIND} = "{STRUCT_KIND}",',
    '}',
    '',
    '/** An ABI `bool`, which a JSON table row encodes as `0` or `1`. */',
    'export interface SysioBooleanValueDescriptor {',
    '  /** Descriptor discriminator. */',
    f'  readonly kind: {BOOLEAN_DESCRIPTOR_KIND}.{BOOLEAN_KIND}',
    '}',
    '',
    '/** An ABI array whose elements hold ABI `bool` values. */',
    'export interface SysioBooleanArrayDescriptor {',
    '  /** Descriptor discriminator. */',
    f'  readonly kind: {BOOLEAN_DESCRIPTOR_KIND}.{ARRAY_KIND}',
    '  /** Where the `bool` values sit inside each element. */',
    '  readonly items: SysioBooleanDescriptor',
    '}',
    '',
    '/** An ABI struct with fields that hold ABI `bool` values; fields holding none are omitted. */',
    'export interface SysioBooleanStructDescriptor {',
    '  /** Descriptor discriminator. */',
    f'  readonly kind: {BOOLEAN_DESCRIPTOR_KIND}.{STRUCT_KIND}',
    '  /** Field descriptors, keyed by the ABI field name a JSON table row uses. */',
    '  readonly fields: SysioBooleanFieldDescriptors',
    '}',
    '',
    '/** ABI field name -> where the `bool` values sit inside that field. */',
    'export interface SysioBooleanFieldDescriptors {',
    '  /** Descriptor of one field. */',
    '  readonly [field: string]: SysioBooleanDescriptor',
    '}',
    '',
    '/** Where the ABI `bool` values sit inside a value of one ABI type; optionals and binary extensions are described by their inner type. */',
    'export type SysioBooleanDescriptor =',
    '  | SysioBooleanValueDescriptor',
    '  | SysioBooleanArrayDescriptor',
    '  | SysioBooleanStructDescriptor',
    '',
    '/** Table name -> its row descriptor, for the tables of one contract whose rows hold ABI `bool` values. */',
    'export type SysioTableBooleanDescriptors<Name extends SysioContractName> = {',
    '  readonly [TableName in keyof SysioContractMapping[Name]["tables"]]?: SysioBooleanStructDescriptor',
    '}',
    '',
]


# ---------------------------------------------------------------------------
# Main generation
# ---------------------------------------------------------------------------

def generate(abi_files: list[str], output_dir: str, style: str) -> None:
    """Process all ABIs and write JSON Schema + TypeScript output."""
    os.makedirs(os.path.join(output_dir, 'schema'), exist_ok=True)
    os.makedirs(os.path.join(output_dir, 'typescript'), exist_ok=True)

    all_definitions: dict = {}
    # (name, prefix, action_names, table_names, table_boolean_descriptors)
    contract_registry: list[tuple[str, str, list[str], list[str], dict]] = []
    ts_lines: list[str] = [
        '// noinspection SpellCheckingInspection',
        '/**',
        ' * Auto-generated TypeScript types for Wire system contracts.',
        ' * Generated by generate-sysio-contract-types.py',
        ' *',
        f' * Property naming style: {style}',
        ' */',
        '',
        '/** Extended asset type. */',
        'export interface ExtendedAsset {',
        f'  {convert_member("quantity", style)}: string',
        f'  {convert_member("contract", style)}: string',
        '}',
        '',
    ]

    for abi_path in abi_files:
        with open(abi_path) as f:
            abi = json.load(f)

        contract_name = os.path.basename(abi_path).replace('.abi', '')
        contract_prefix = to_pascal(contract_name)

        structs_map = {s['name']: s for s in abi.get('structs', [])}
        action_names = {a['name'] for a in abi.get('actions', [])}
        type_aliases = {t['new_type_name']: t['type'] for t in abi.get('types', [])}
        variants_map = {v['name']: v for v in abi.get('variants', [])}

        enums_map = {e['name']: e for e in abi.get('enums', [])}

        ts_lines.append(f'// ── {contract_name} ──')
        ts_lines.append('')

        # Enums
        for enum_def in abi.get('enums', []):
            ename = enum_def['name']
            values = enum_def.get('values', [])
            underlying = enum_def.get('type', 'uint8')

            # Strip trailing _t and append Type (chain_kind_t -> ChainKindType)
            enum_base = ename[:-2] if ename.endswith('_t') else ename
            ts_enum_name = contract_prefix + to_pascal(enum_base) + ('Type' if ename.endswith('_t') else '')
            schema_key = f'{contract_name}::enum::{ename}'

            # JSON Schema — integer enum with const descriptions
            enum_values = [v['value'] for v in values]
            enum_names = [v['name'] for v in values]
            schema_def: dict = {
                'type': 'integer',
                'enum': enum_values,
                'description': f'Enum {ename} ({underlying}): ' + ', '.join(
                    f'{v["name"]}={v["value"]}' for v in values
                ),
            }
            all_definitions[schema_key] = schema_def

            # TypeScript — const enum
            ts_lines.append(f'/** {contract_name}::{ename} (enum, {underlying}) */')
            ts_lines.append(f'export enum {ts_enum_name} {{')
            # Strip enum base name prefix from value names
            # e.g. chain_kind_t value "chain_kind_ethereum" -> "ethereum"
            enum_prefix = enum_base + '_'
            for v in values:
                vname = v['name']
                if vname.startswith(enum_prefix):
                    vname = vname[len(enum_prefix):]
                ts_lines.append(f'  {vname} = {v["value"]},')
            ts_lines.append('}')
            ts_lines.append('')

        for struct in abi.get('structs', []):
            sname = struct['name']
            fields = struct_fields(sname, structs_map, type_aliases)
            suffix = 'Action' if sname in action_names else 'Type'

            # Type name is always PascalCase regardless of --style
            ts_name = contract_prefix + to_pascal(sname) + suffix
            schema_key = f'{contract_name}::{sname}'

            # JSON Schema
            properties = {}
            required = []
            for field in fields:
                ftype = field['type']
                schema_val = abi_type_to_schema(ftype, structs_map, type_aliases, enums_map)
                resolved = resolve_type(ftype, type_aliases)
                for member in member_variants(field['name'], style):
                    properties[member] = dict(schema_val)
                    # In 'both' mode all properties are optional
                    if style != 'both' and not resolved.endswith(('?', '$')):
                        required.append(member)

            schema_def: dict = {'type': 'object', 'properties': properties}
            if required:
                schema_def['required'] = required
            all_definitions[schema_key] = schema_def

            # TypeScript
            kind_label = 'action' if sname in action_names else 'type'
            ts_lines.append(f'/** {contract_name}::{sname} ({kind_label}) */')
            ts_lines.append(f'export interface {ts_name} {{')
            for field in fields:
                ftype = field['type']
                resolved = resolve_type(ftype, type_aliases)
                ts_type = abi_type_to_ts(ftype, structs_map, type_aliases, contract_prefix, enums_map)
                for member in member_variants(field['name'], style):
                    # In 'both' mode every property is optional
                    if style == 'both':
                        optional = '?'
                    else:
                        optional = '?' if resolved.endswith(('?', '$')) else ''
                    ts_lines.append(f'  {member}{optional}: {ts_type}')
            ts_lines.append('}')
            ts_lines.append('')

        # ── typed-client surface: Sysio<Pascal>Contract (actions + tables) ──
        ts_lines.extend(emit_contract_interface(abi, contract_name, contract_prefix))
        contract_registry.append((contract_name, contract_prefix,
            [a['name'] for a in abi.get('actions', [])], [t['name'] for t in abi.get('tables', [])],
            table_boolean_descriptors(abi, structs_map, type_aliases, variants_map)))

    # ── contract registry: SysioContractName + Account + Mapping + Definitions ──
    ts_lines.append('// ── contract registry ──')
    ts_lines.append('')
    ts_lines.append('/** Short contract name - key into SysioContractMapping / SysioContractAccount. */')
    ts_lines.append('export enum SysioContractName {')
    for contract_name, *_ in contract_registry:
        short = short_contract_name(contract_name)
        ts_lines.append(f'  {short} = "{short}",')
    ts_lines.append('}')
    ts_lines.append('')
    ts_lines.append('/** On-chain account per contract (default sysio.<name>; system/bios -> sysio). */')
    ts_lines.append('export const SysioContractAccount: Record<SysioContractName, string> = {')
    for contract_name, *_ in contract_registry:
        short = short_contract_name(contract_name)
        account = DEPLOY_ACCOUNT_OVERRIDES.get(short, contract_name)
        ts_lines.append(f'  [SysioContractName.{short}]: "{account}",')
    ts_lines.append('}')
    ts_lines.append('')
    ts_lines.append('/** Each contract -> its action+table surface, for the typed contract client. */')
    ts_lines.append('export interface SysioContractMapping {')
    for contract_name, contract_prefix, *_ in contract_registry:
        short = short_contract_name(contract_name)
        ts_lines.append(f'  [SysioContractName.{short}]: {contract_prefix}Contract')
    ts_lines.append('}')
    ts_lines.append('')
    ts_lines.extend(BOOLEAN_DESCRIPTOR_TYPES)
    ts_lines.append('/** Runtime action/table names + account per contract (the typed client validates against this). */')
    ts_lines.append('export interface SysioContractDefinition<Name extends SysioContractName> {')
    ts_lines.append('  /** Short contract name. */')
    ts_lines.append('  readonly name: Name')
    ts_lines.append('  /** Default on-chain account hosting the contract. */')
    ts_lines.append('  readonly account: string')
    ts_lines.append('  /** ABI action names. */')
    ts_lines.append('  readonly actions: ReadonlyArray<string>')
    ts_lines.append('  /** ABI table names. */')
    ts_lines.append('  readonly tables: ReadonlyArray<string>')
    ts_lines.append('  /** Row descriptors of the tables whose rows hold ABI `bool` values. */')
    ts_lines.append('  readonly tableBooleans: SysioTableBooleanDescriptors<Name>')
    ts_lines.append('}')
    ts_lines.append('export const SysioContractDefinitions: {')
    ts_lines.append('  readonly [Name in SysioContractName]: SysioContractDefinition<Name>')
    ts_lines.append('} = {')
    for contract_name, _prefix, action_names, table_names, table_booleans in contract_registry:
        short = short_contract_name(contract_name)
        account = DEPLOY_ACCOUNT_OVERRIDES.get(short, contract_name)
        actions_arr = ', '.join(f'"{a}"' for a in action_names)
        tables_arr = ', '.join(f'"{t}"' for t in table_names)
        ts_lines.append(f'  [SysioContractName.{short}]: {{ name: SysioContractName.{short}, account: "{account}", '
                        f'actions: [{actions_arr}], tables: [{tables_arr}], '
                        f'tableBooleans: {emit_table_boolean_descriptors(table_booleans)} }},')
    ts_lines.append('}')
    ts_lines.append('')

    # Write JSON Schema
    schema = {
        '$schema': 'https://json-schema.org/draft/2020-12/schema',
        'title': 'Wire System Contract Types',
        'description': f'JSON Schema for all Wire system contract ABI types (style: {style})',
        'definitions': all_definitions,
    }
    schema_path = os.path.join(output_dir, 'schema', 'system-contracts.schema.json')
    with open(schema_path, 'w') as f:
        json.dump(schema, f, indent=2)
    print(f'Written: {schema_path} ({len(all_definitions)} definitions)')

    # Write TypeScript
    ts_path = os.path.join(output_dir, 'typescript', 'SysioContractTypes.ts')
    with open(ts_path, 'w') as f:
        f.write('\n'.join(ts_lines).rstrip('\n') + '\n')
    iface_count = sum(1 for line in ts_lines if line.startswith('export interface'))
    print(f'Written: {ts_path} ({iface_count} interfaces)')


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def run_cli() -> None:
    """Load the optional Click dependency only when the CLI is executed.

    The generator's core is imported by CTest unit tests and other Python
    callers that do not need command-line parsing. Keeping Click behind this
    boundary lets those callers run in the repository's minimal Python test
    environments while preserving the existing CLI surface.
    """
    import click

    @click.command()
    @click.option('-B', '--build-dir', required=True, type=click.Path(exists=True, file_okay=False),
                  help='Path to wire-sysio build directory.')
    @click.option('-O', '--output-dir', required=True, type=click.Path(),
                  help='Output directory for generated types.')
    @click.option('-P', '--style', type=click.Choice(['snake', 'camel', 'both'], case_sensitive=False),
                  default='snake', show_default=True,
                  help='Property naming style for type members. "both" emits snake + camel (all optional).')
    @click.option('-f', '--force', is_flag=True, default=False,
                  help='Overwrite if output directory is not empty.')
    def main(build_dir: str, output_dir: str, style: str, force: bool) -> None:
        """Generate JSON Schema and TypeScript types from Wire system contract ABIs."""
        # Check output dir
        if os.path.isdir(output_dir) and os.listdir(output_dir) and not force:
            raise click.ClickException(
                f'Output directory is not empty: {output_dir} (use --force to overwrite)')

        # Gather ABIs
        contracts_dir = os.path.join(build_dir, 'contracts')
        abi_files = sorted(
            str(p) for p in Path(contracts_dir).glob('sysio.*/sysio.*.abi')
            if '.bad.' not in p.name  # skip known bad ABIs like sysio.token.bad.abi
        )

        if not abi_files:
            raise click.ClickException(f'No sysio.*.abi files found in {contracts_dir}/')

        click.echo(f'Found {len(abi_files)} ABI files:')
        for abi_file in abi_files:
            click.echo(f'  {abi_file}')

        generate(abi_files, output_dir, style)

        click.echo()
        click.echo('Generation complete:')
        click.echo(f'  Schema:     {output_dir}/schema/system-contracts.schema.json')
        click.echo(f'  TypeScript: {output_dir}/typescript/SysioContractTypes.ts')
        click.echo(f'  Style:      {style}')

    main()


if __name__ == '__main__':
    run_cli()
