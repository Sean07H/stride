#!/usr/bin/env python3
"""
Stride compiler v0.1

A specialized language/compiler prototype for data-oriented simulations
(games/physics; the same columnar model also fits analytical data).

Language restrictions are deliberate -- they are what makes aggressive
optimization provably safe:
  * data lives in separate columns (structure-of-arrays), 64-byte aligned
  * a kernel is one implicit loop over all elements (index i)
  * kernels cannot allocate, chase pointers, or index another element
  * all statements in a kernel are fused into that single loop

v0.1 emits C and uses GCC/Clang as the machine-code backend. The roadmap
to an LLVM backend + superoptimizer is in README.md.
"""

from __future__ import annotations

import argparse
import itertools
import json
import os
import platform
import re
import shutil
import subprocess
import struct
import sys
import tempfile
import time
from dataclasses import dataclass, field as dc_field
from pathlib import Path


C_TYPES = {
    "f16": "_Float16",
    "f32": "float",
    "f64": "double",
    "i32": "int32_t",
    "i64": "int64_t",
    "u32": "uint32_t",
    "u64": "uint64_t",
}


def c_type(t: str) -> str:
    """C spelling of a Stride type, including FFI pointer types
    ('*f32' -> 'float *', '*void' -> 'void *', bare 'void' -> 'void')."""
    if t.startswith("*"):
        base = t[1:]
        return "void *" if base == "void" else C_TYPES[base] + " *"
    if t == "void":
        return "void"
    return C_TYPES[t]


STRIDE_VERSION = "1.20.0"


FUNCTIONS = {
    "sqrt": "sqrtf",
    "fabs": "fabsf",
    "sin": "sinf",
    "cos": "cosf",
    "exp": "expf",
    "log": "logf",
    "abs": "fabsf",
    "min": "fminf",
    "max": "fmaxf",
    "floor": "floorf",
    "ceil": "ceilf",
    "pow": "powf",
    "raycast_dist": "stride_raycast_dist",
}


@dataclass
class Field:
    name: str
    type: str


@dataclass
class Entity:
    name: str
    count: int
    capacity: int = 0  # 0 = same as count (allocation size; count = active)
    fields: list[Field] = dc_field(default_factory=list)


@dataclass
class Kernel:
    name: str
    params: list[Field] = dc_field(default_factory=list)  # reused: name+type
    statements: list[tuple[str, str, str, str | None]] = dc_field(default_factory=list)
    entity_name: str = ""  # optional entity selector (first bare kernel param)


@dataclass
class UserFunc:
    name: str
    params: list[Field] = dc_field(default_factory=list)  # reused: name+type
    ret_type: str = "f32"
    body: str = ""  # single expression over params (+ other funcs/builtins)


@dataclass
class VoxelWorld:
    name: str
    chunks_x: int = 8
    chunks_z: int = 8
    chunk_size: int = 16
    height: int = 64
    blocks: dict[str, int] = dc_field(default_factory=dict)


@dataclass
class BuilderOp:
    kind: str  # house | tower | bridge
    x: int = 0
    z: int = 0
    x2: int = 0
    z2: int = 0
    options: dict[str, str] = dc_field(default_factory=dict)


@dataclass
class Program:
    entity: Entity | None = None
    entities: list[Entity] = dc_field(default_factory=list)  # all declared (entity == entities[0])
    kernels: list[Kernel] = dc_field(default_factory=list)
    funcs: list[UserFunc] = dc_field(default_factory=list)
    ffi_funcs: list[UserFunc] = dc_field(default_factory=list)  # ffi decls (no body)
    aliases: dict[str, str] = dc_field(default_factory=dict)  # type alias name -> target type (v1.17)
    enums: dict[str, dict[str, int]] = dc_field(default_factory=dict)  # enum name -> {member: int value} (v1.17)
    world: VoxelWorld | None = None
    # Sequence of str ops ("terrain", "sunlight", "mesh all", "update",
    # "render preview") and BuilderOp objects, in source order.
    voxel_ops: list = dc_field(default_factory=list)


class StrideError(Exception):
    pass


# --------------------------------------------------------------------------
# Parsing
# --------------------------------------------------------------------------

ENTITY_RE = re.compile(r"^entity\s+(\w+)\s+count\s*=\s*([0-9_]+)(?:\s+capacity\s*=\s*([0-9_]+))?\s*\{$")
FIELD_RE = re.compile(r"^(\w+)\s*:\s*(\*?\w+)$")
KERNEL_RE = re.compile(r"^kernel\s+(\w+)\s*\((.*?)\)\s*\{$")
PARAM_RE = re.compile(r"^(\w+)\s*:\s*(\*?\w+)$")
STMT_RE = re.compile(r"^(\w+)(?:\[\s*(\w+)\s*\[\s*i\s*\]\s*\]|\[\s*i\s*\])\s*(\+=|-=|\*=|/=|=)\s*(.+)$")
FUNC_RE = re.compile(r"^func\s+(\w+)\s*\((.*?)\)\s*->\s*(\*?\w+)\s*\{$")
FFI_RE = re.compile(r"^ffi\s+(\w+)\s*\((.*?)\)\s*->\s*(\*?\w+)\s*$")
TYPE_ALIAS_RE = re.compile(r"^type\s+(\w+)\s*=\s*(\*?\w+)$")
ENUM_RE = re.compile(r"^enum\s+(\w+)\s*\{$")
ENUM_MEMBER_RE = re.compile(r"^(\w+)(?:\s*=\s*(-?\d+))?$")
ENUM_REF_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\.\s*([A-Za-z_]\w*)")
WORLD_RE = re.compile(r"^world\s+(\w+)\s*\{$")
BUILD_RE = re.compile(r"^build\s*\{$")
WORLD_SET_RE = re.compile(r"^(\w+)\s*=\s*(-?\d+)$")
BLOCK_DEF_RE = re.compile(r"^(\w+)\s*=\s*(-?\d+)$")
HOUSE_RE = re.compile(r"^house at \((-?\d+),\s*(-?\d+)\) \{\s*$")
TOWER_RE = re.compile(r"^tower at \((-?\d+),\s*(-?\d+)\) \{\s*$")
BRIDGE_RE = re.compile(r"^bridge from \((-?\d+),\s*(-?\d+)\) to \((-?\d+),\s*(-?\d+)\) \{\s*$")
STREAM_RE = re.compile(r"^stream to \((-?\d+),\s*(-?\d+)\)\s*$")
SAVE_RE = re.compile(r"^save game\s*$")
LOAD_RE = re.compile(r"^load game\s*$")
OPTION_RE = re.compile(r"^(\w+)\s*=\s*([A-Za-z0-9_.-]+)$")
CANONICAL_BLOCK_IDS = {
    "air": 0, "grass": 1, "dirt": 2, "stone": 3, "wood": 4,
    "leaves": 5, "glass": 6, "planks": 7, "sand": 8, "brick": 9, "lamp": 10,
}
IDENT_RE = re.compile(r"[A-Za-z_]\w*")
FORBIDDEN_EXPR_CHARS = set("[]{};\"'`\\")


def parse_params(text: str, lineno: int, allow_pointers: bool = False,
                 type_names: frozenset[str] = frozenset()) -> tuple[list[Field], str]:
    """Parse kernel params; a leading bare identifier (no colon) is
    the entity selector for multi-entity programs. Pointer types
    ('*f32') are accepted only where allow_pointers (ffi decls);
    alias/enum names in type_names are accepted everywhere and
    resolved to builtin types after the full parse."""
    text = text.strip()
    if not text:
        return [], ""
    params: list[Field] = []
    entity_name = ""
    for part in text.split(","):
        part = part.strip()
        m = PARAM_RE.match(part)
        if not m:
            if re.fullmatch(r"[A-Za-z_]\w*", part):
                if entity_name:
                    raise StrideError(f"line {lineno}: duplicate entity selector in kernel params")
                if params:
                    raise StrideError(f"line {lineno}: entity selector must be the first kernel parameter")
                entity_name = part
                continue
            raise StrideError(f"line {lineno}: bad parameter {part!r} (want 'name: type' or an entity name)")
        name, typ = m.group(1), m.group(2)
        base = typ[1:] if typ.startswith("*") else typ
        if typ.startswith("*") and not allow_pointers:
            raise StrideError(f"line {lineno}: pointer type {typ!r} is only allowed in ffi declarations")
        if base == "void" and not typ.startswith("*"):
            raise StrideError(f"line {lineno}: 'void' is not a value type (use *void for opaque pointers in ffi)")
        if base != "void" and base not in C_TYPES and base not in type_names:
            raise StrideError(f"line {lineno}: unknown type {typ!r}")
        params.append(Field(name, typ))
    return params, entity_name


def parse(source: str, origin: str) -> Program:
    entities: list[Entity] = []
    current_entity: Entity | None = None
    kernels: list[Kernel] = []
    funcs: list[UserFunc] = []
    ffis: list[UserFunc] = []
    world: VoxelWorld | None = None
    voxel_ops: list = []
    state = "top"
    current_kernel: Kernel | None = None
    current_func: UserFunc | None = None
    current_builder: BuilderOp | None = None
    aliases: dict[str, str] = {}
    enums: dict[str, dict[str, int]] = {}
    enum_name: str = ""
    enum_members: dict[str, int] | None = None
    # Pre-scan type names (aliases/enums) at brace depth 0 so the main
    # parse can accept them in type position before their declaration.
    _pre_type_names: set[str] = set()
    _depth = 0
    for _raw in source.splitlines():
        _line = _raw.split("//", 1)[0].strip()
        if _depth == 0 and _line:
            _m = TYPE_ALIAS_RE.match(_line) or ENUM_RE.match(_line)
            if _m:
                _pre_type_names.add(_m.group(1))
        _depth = max(0, _depth + _line.count("{") - _line.count("}"))
    type_names = frozenset(_pre_type_names)

    for lineno, raw in enumerate(source.splitlines(), start=1):
        line = raw.split("//", 1)[0].strip()
        if not line:
            continue

        if state == "top":
            m = ENTITY_RE.match(line)
            if m:
                if any(e.name == m.group(1) for e in entities) or (
                    current_entity is not None and current_entity.name == m.group(1)
                ):
                    raise StrideError(f"line {lineno}: duplicate entity {m.group(1)!r}")
                current_entity = Entity(
                    name=m.group(1),
                    count=int(m.group(2).replace("_", "")),
                    capacity=int(m.group(3).replace("_", "")) if m.group(3) else 0,
                )
                if current_entity.capacity and current_entity.capacity < current_entity.count:
                    raise StrideError(
                        f"line {lineno}: entity {current_entity.name}: capacity "
                        f"({current_entity.capacity}) must be >= count ({current_entity.count})"
                    )
                state = "entity"
                continue
            m = KERNEL_RE.match(line)
            if m:
                kparams, kentity = parse_params(m.group(2), lineno, type_names=type_names)
                current_kernel = Kernel(name=m.group(1), params=kparams, entity_name=kentity)
                kernels.append(current_kernel)
                state = "kernel"
                continue
            m = FUNC_RE.match(line)
            if m:
                fparams, fentity = parse_params(m.group(2), lineno, type_names=type_names)
                if fentity:
                    raise StrideError(f"line {lineno}: func may not have an entity selector")
                if m.group(3).startswith("*"):
                    raise StrideError(f"line {lineno}: func may not return a pointer type (pointers are ffi-only)")
                if m.group(3) not in C_TYPES and m.group(3) not in type_names:
                    raise StrideError(f"line {lineno}: unknown type {m.group(3)!r}")
                current_func = UserFunc(name=m.group(1), params=fparams, ret_type=m.group(3))
                funcs.append(current_func)
                state = "func"
                continue
            m = FFI_RE.match(line)
            if m:
                fparams, fentity = parse_params(m.group(2), lineno, allow_pointers=True, type_names=type_names)
                if fentity:
                    raise StrideError(f"line {lineno}: ffi may not have an entity selector")
                _rbase = m.group(3)[1:] if m.group(3).startswith("*") else m.group(3)
                if _rbase != "void" and _rbase not in C_TYPES and _rbase not in type_names:
                    raise StrideError(f"line {lineno}: unknown type {m.group(3)!r}")
                ffis.append(UserFunc(name=m.group(1), params=fparams, ret_type=m.group(3)))
                continue
            m = TYPE_ALIAS_RE.match(line)
            if m:
                if m.group(1) in C_TYPES:
                    raise StrideError(f"line {lineno}: type alias {m.group(1)!r} shadows a builtin type")
                if m.group(1) in aliases:
                    raise StrideError(f"line {lineno}: duplicate type alias {m.group(1)!r}")
                aliases[m.group(1)] = m.group(2)
                continue
            m = ENUM_RE.match(line)
            if m:
                if m.group(1) in C_TYPES:
                    raise StrideError(f"line {lineno}: enum {m.group(1)!r} shadows a builtin type")
                if m.group(1) in enums:
                    raise StrideError(f"line {lineno}: duplicate enum {m.group(1)!r}")
                enum_name = m.group(1)
                enum_members = {}
                enums[enum_name] = enum_members
                state = "enum"
                continue
            m = WORLD_RE.match(line)
            if m:
                if world is not None:
                    raise StrideError(f"line {lineno}: second world declared (v0.2 supports one)")
                world = VoxelWorld(name=m.group(1))
                state = "world"
                continue
            if BUILD_RE.match(line):
                state = "build"
                continue
            raise StrideError(f"line {lineno}: unexpected top-level line {line!r}")

        elif state == "func":
            if current_func is None:
                raise StrideError(f"line {lineno}: internal parser error")
            if line == "}":
                if not current_func.body:
                    raise StrideError(f"line {lineno}: func {current_func.name} has an empty body (want one expression)")
                current_func = None
                state = "top"
                continue
            if current_func.body:
                raise StrideError(f"line {lineno}: func {current_func.name} body must be a single expression")
            bad = FORBIDDEN_EXPR_CHARS & set(line)
            if bad:
                raise StrideError(f"line {lineno}: forbidden character(s) {sorted(bad)} in func body")
            current_func.body = line
            continue

        elif state == "entity":
            if current_entity is None:
                raise StrideError(f"line {lineno}: internal parser error")
            if line == "}":
                if not current_entity.fields:
                    raise StrideError(f"line {lineno}: entity has no fields")
                entities.append(current_entity)
                current_entity = None
                state = "top"
                continue
            m = FIELD_RE.match(line)
            if not m:
                raise StrideError(f"line {lineno}: bad field line {line!r} (want 'name: type')")
            name, typ = m.group(1), m.group(2)
            if typ.startswith("*"):
                raise StrideError(f"line {lineno}: pointer type {typ!r} is only allowed in ffi declarations")
            if typ not in C_TYPES and typ not in type_names:
                raise StrideError(f"line {lineno}: unknown type {typ!r}")
            if any(f.name == name for f in current_entity.fields):
                raise StrideError(f"line {lineno}: duplicate field {name!r}")
            current_entity.fields.append(Field(name, typ))

        elif state == "world":
            if world is None:
                raise StrideError(f"line {lineno}: internal parser error")
            if line == "}":
                state = "top"
                continue
            if line == "blocks {":
                state = "world_blocks"
                continue
            m = WORLD_SET_RE.match(line)
            if not m:
                raise StrideError(f"line {lineno}: bad world setting {line!r} (want 'chunks_x = 8' or 'blocks {{')")
            key, value = m.group(1), int(m.group(2))
            if key not in ("chunks_x", "chunks_z", "chunk_size", "height"):
                raise StrideError(f"line {lineno}: unknown world setting {key!r}")
            setattr(world, key, value)

        elif state == "world_blocks":
            if world is None:
                raise StrideError(f"line {lineno}: internal parser error")
            if line == "}":
                state = "world"
                continue
            m = BLOCK_DEF_RE.match(line)
            if not m:
                raise StrideError(f"line {lineno}: bad block definition {line!r} (want 'stone = 3')")
            bname, bid = m.group(1), int(m.group(2))
            if bname in world.blocks:
                raise StrideError(f"line {lineno}: duplicate block {bname!r}")
            if bid < 0 or bid > 65535:
                raise StrideError(f"line {lineno}: block id {bid} out of range")
            world.blocks[bname] = bid

        elif state == "build":
            if line == "}":
                state = "top"
                continue
            if line in ("terrain", "sunlight", "mesh all", "update", "render preview"):
                voxel_ops.append(line)
                continue
            if line == "simulate {":
                current_builder = BuilderOp(kind="simulate")
                voxel_ops.append(current_builder)
                state = "builder"
                continue
            m = STREAM_RE.match(line)
            if m:
                voxel_ops.append(BuilderOp(kind="stream", x=int(m.group(1)), z=int(m.group(2))))
                continue
            if SAVE_RE.match(line):
                voxel_ops.append(BuilderOp(kind="save"))
                continue
            if LOAD_RE.match(line):
                voxel_ops.append(BuilderOp(kind="load"))
                continue
            m = HOUSE_RE.match(line)
            if m:
                current_builder = BuilderOp(kind="house", x=int(m.group(1)), z=int(m.group(2)))
                voxel_ops.append(current_builder)
                state = "builder"
                continue
            m = TOWER_RE.match(line)
            if m:
                current_builder = BuilderOp(kind="tower", x=int(m.group(1)), z=int(m.group(2)))
                voxel_ops.append(current_builder)
                state = "builder"
                continue
            m = BRIDGE_RE.match(line)
            if m:
                current_builder = BuilderOp(
                    kind="bridge",
                    x=int(m.group(1)), z=int(m.group(2)),
                    x2=int(m.group(3)), z2=int(m.group(4)),
                )
                voxel_ops.append(current_builder)
                state = "builder"
                continue
            raise StrideError(
                f"line {lineno}: bad build statement {line!r} "
                "(want terrain | sunlight | mesh all | update | render preview | house/tower/bridge ...)"
            )

        elif state == "builder":
            if line == "}":
                current_builder = None
                state = "build"
                continue
            if current_builder is None:
                raise StrideError(f"line {lineno}: internal parser error")
            m = OPTION_RE.match(line)
            if not m:
                raise StrideError(f"line {lineno}: bad builder option {line!r} (want 'width = 12')")
            current_builder.options[m.group(1)] = m.group(2)

        elif state == "enum":
            if enum_members is None:
                raise StrideError(f"line {lineno}: internal parser error")
            if line == "}":
                if not enum_members:
                    raise StrideError(f"line {lineno}: enum {enum_name!r} has no members")
                enum_members = None
                state = "top"
                continue
            m = ENUM_MEMBER_RE.match(line)
            if not m:
                raise StrideError(f"line {lineno}: bad enum member {line!r} (want 'Name' or 'Name = 5')")
            if m.group(1) in enum_members:
                raise StrideError(f"line {lineno}: duplicate enum member {m.group(1)!r}")
            if m.group(2) is not None:
                enum_members[m.group(1)] = int(m.group(2))
            else:
                enum_members[m.group(1)] = (enum_members[next(reversed(enum_members))] + 1) if enum_members else 0

        elif state == "kernel":
            if line == "}":
                if not current_kernel.statements:
                    raise StrideError(f"line {lineno}: kernel {current_kernel.name!r} is empty")
                current_kernel = None
                state = "top"
                continue
            if current_kernel is None:
                raise StrideError(f"line {lineno}: internal parser error")
            m = STMT_RE.match(line)
            if not m:
                raise StrideError(
                    f"line {lineno}: bad kernel statement {line!r} "
                    "(want e.g. \"x[i] = x[i] + vx[i] * dt\")"
                )
            target, sidx, op, expr = m.group(1), m.group(2), m.group(3), m.group(4).strip()
            # "[i]", stencil "[i<+->k]" and indirect "[p[i]]" are legal.
            expr_without_index = re.sub(r"\[\s*\w+\s*\[\s*i\s*\]\s*\]", "", expr)
            expr_without_index = re.sub(r"\[\s*i\s*(?:[+-]\s*\d+)?\s*\]", "", expr_without_index)
            bad = FORBIDDEN_EXPR_CHARS & set(expr_without_index)
            if bad:
                raise StrideError(
                    f"line {lineno}: forbidden character(s) {sorted(bad)} in expression; "
                    "kernels may not index other elements or allocate"
                )
            current_kernel.statements.append((target, op, expr, sidx))

    if state != "top":
        raise StrideError("unexpected end of file: unclosed block (missing '}')")

    # Resolve type aliases and enum types to builtin scalar types
    # (v1.17). Aliases may chain and may target enums (-> i32) or,
    # for ffi declarations, pointer types. Cycles and unknown
    # targets are errors even when an alias is never used.
    def _resolve_type(t: str, chain: tuple[str, ...] = (), allow_void: bool = False) -> str:
        if t.startswith("*"):
            b = t[1:]
            if b == "void":
                return "*void"
            return "*" + _resolve_type(b, chain)
        if t == "void":
            if allow_void:
                return "void"
            raise StrideError("unknown type 'void' (bare void is not a value type; use *void in ffi)")
        if t in C_TYPES:
            return t
        if t in enums:
            return "i32"
        if t in aliases:
            if t in chain:
                raise StrideError(f"cyclic type alias: {' -> '.join(chain + (t,))}")
            return _resolve_type(aliases[t], chain + (t,))
        raise StrideError(f"unknown type {t!r}")

    if aliases.keys() & enums.keys():
        raise StrideError(f"type name(s) declared as both alias and enum: {sorted(aliases.keys() & enums.keys())}")
    for _an in aliases:
        _resolve_type(_an)  # validate target chains eagerly
    _entity_names = {e.name for e in entities}
    for _tn in list(aliases) + list(enums):
        if _tn in _entity_names:
            raise StrideError(f"type name {_tn!r} collides with an entity of the same name")

    def _resolve_field_type(t: str, where: str) -> str:
        r = _resolve_type(t)
        if r.startswith("*"):
            raise StrideError(f"{where}: pointer type {r!r} is only allowed in ffi declarations")
        return r

    for e in entities:
        for f in e.fields:
            f.type = _resolve_field_type(f.type, f"entity {e.name} field {f.name!r}")
    for k in kernels:
        for p in k.params:
            p.type = _resolve_field_type(p.type, f"kernel {k.name} parameter {p.name!r}")
    for fn in funcs:
        for p in fn.params:
            p.type = _resolve_field_type(p.type, f"func {fn.name} parameter {p.name!r}")
        fn.ret_type = _resolve_field_type(fn.ret_type, f"func {fn.name} return type")
    for fn in ffis:
        for p in fn.params:
            p.type = _resolve_type(p.type)
        fn.ret_type = _resolve_type(fn.ret_type, allow_void=True)

    if world is not None:
        if entities or current_entity is not None or kernels:
            raise StrideError("a Stride program is either an entity/kernel program or a voxel world program, not both")
        if not world.blocks:
            raise StrideError("world declares no blocks")
        for key in ("chunks_x", "chunks_z", "chunk_size", "height"):
            v = getattr(world, key)
            if v < 1 or v > 256:
                raise StrideError(f"world {key} = {v} out of range (1..256)")
        if world.chunk_size != 16:
            raise StrideError(
                "world chunk_size must be 16: Stride voxel worlds use fixed "
                "16x16 chunk columns (Minecraft section geometry), which the "
                "bit-row mesher and slab specializations rely on"
            )
        for bname, bid in world.blocks.items():
            expected = CANONICAL_BLOCK_IDS.get(bname)
            if expected is not None and bid != expected:
                raise StrideError(
                    f"block {bname!r} must have id {expected} (v0.2 canonical ids); got {bid}"
                )
        allowed_options = {
            "house": {"width", "depth", "wall_height", "material", "roof", "windows"},
            "tower": {"height", "radius", "material", "lamp"},
            "bridge": {"width", "material"},
            "simulate": {"rounds", "edits_per_round", "seed"},
            "stream": set(),  # stream to (x, z): no options
            "save": set(),    # save game: no options
            "load": set(),    # load game: no options
        }
        material_keys = {"material", "roof", "windows", "lamp"}
        for op in voxel_ops:
            if isinstance(op, BuilderOp):
                unknown = set(op.options) - allowed_options[op.kind]
                if unknown:
                    raise StrideError(f"{op.kind} builder: unknown option(s) {sorted(unknown)}")
                for key, value in op.options.items():
                    if key in material_keys:
                        if value not in world.blocks and not value.isdigit():
                            raise StrideError(f"{op.kind} builder: unknown block {value!r} for {key}")
                    else:
                        try:
                            int(value)
                        except ValueError:
                            raise StrideError(f"{op.kind} builder: option {key} must be an integer, got {value!r}")
        if funcs:
            raise StrideError("funcs are not supported in voxel programs (entity mode only)")
        if ffis:
            raise StrideError("ffi declarations are not supported in voxel programs (entity mode only)")
        return Program(world=world, voxel_ops=voxel_ops)

    if not entities:
        raise StrideError("no entity declared")
    if not kernels:
        raise StrideError("no kernel declared")

    # Semantic checks that the optimizer will rely on.
    entities_by_name: dict[str, Entity] = {}
    for e in entities:
        if e.name in entities_by_name:
            raise StrideError(f"duplicate entity {e.name!r}")
        entities_by_name[e.name] = e
    # FFI declarations (v1.16): prototypes for native C functions the
    # program calls exactly like user funcs. Bodies live in host/linked
    # C code; the compiler emits only the prototype. FFI names share
    # the callable namespace with funcs (duplicates/shadowing errors).
    ffi_by_name: dict[str, UserFunc] = {}
    for fn in ffis:
        if fn.name in ffi_by_name:
            raise StrideError(f"duplicate ffi declaration {fn.name!r}")
        if fn.name in BUILTIN_ARITY:
            raise StrideError(f"ffi {fn.name!r} shadows a builtin function")
        _pnames = [p.name for p in fn.params]
        if len(set(_pnames)) != len(_pnames):
            raise StrideError(f"ffi {fn.name}: duplicate parameter name")
        ffi_by_name[fn.name] = fn
    # FFI names are emitted bare in C, so they must not collide with
    # kernel locals (fields and parameters become C locals there) or
    # with generated helper names.
    _all_field_names = {f.name for e in entities for f in e.fields}
    _all_param_names = ({p.name for k in kernels for p in k.params}
                        | {p.name for fn in funcs for p in fn.params})
    for _fn in ffis:
        if _fn.name == "i" or _fn.name in _all_field_names:
            raise StrideError(
                f"ffi {_fn.name!r} collides with a field name (field names become C locals "
                "in kernels and would shadow the ffi function; rename one)")
        if _fn.name in _all_param_names:
            raise StrideError(
                f"ffi {_fn.name!r} collides with a parameter name (parameters become C locals "
                "in kernels; rename one)")
        if _fn.name.startswith(("kernel_", "stride_", "gen_validate_", "gpu_", "FLD_")):
            raise StrideError(f"ffi {_fn.name!r} uses a reserved generated-code prefix")
    # Field/parameter names that collide with the C names builtins map
    # to would shadow the builtin call in generated kernels.
    _c_builtin_names = set(FUNCTIONS.values())
    for e in entities:
        for f in e.fields:
            if f.name in _c_builtin_names:
                raise StrideError(
                    f"entity {e.name}: field {f.name!r} shadows the C builtin {f.name!r} "
                    "used by Stride builtins; rename the field")
    callable_by_name: dict[str, UserFunc] = dict(ffi_by_name)
    # User functions (v1.14): pure single-expression helpers over their
    # own parameters; acyclic call graph (recursion banned); fields are
    # not visible inside funcs.
    func_by_name: dict[str, UserFunc] = {}
    for fn in funcs:
        if fn.name in func_by_name:
            raise StrideError(f"duplicate func {fn.name!r}")
        if fn.name in BUILTIN_ARITY:
            raise StrideError(f"func {fn.name!r} shadows a builtin function")
        if fn.name in ffi_by_name:
            raise StrideError(f"func {fn.name!r} duplicates an ffi declaration")
        func_by_name[fn.name] = fn
    func_name_set = set(func_by_name)
    callable_by_name.update(func_by_name)
    for fn in funcs:
        pnames = [p.name for p in fn.params]
        if len(set(pnames)) != len(pnames):
            raise StrideError(f"func {fn.name}: duplicate parameter name")
        pset = set(pnames)
        _ecoll = pset & set(enums)
        if _ecoll:
            raise StrideError(f"func {fn.name}: parameter(s) shadow enum name(s): {sorted(_ecoll)}")
        _espans = _enum_ref_spans(fn.body, enums, f"func {fn.name}")
        _check_ffi_pointer_args(fn.body, ffi_by_name, f"func {fn.name}",
                                {p.name: p.type for p in fn.params})
        _check_void_ffi(fn.body, ffi_by_name, f"func {fn.name}", allow_whole=False)
        for m in IDENT_RE.finditer(fn.body):
            if any(_s <= m.start() < _e for _s, _e in _espans):
                continue
            ident = m.group(0)
            if fn.body[m.end():].lstrip().startswith("("):
                if ident in BUILTIN_ARITY:
                    _check_call_arity(fn.body, m.end(), ident, f"func {fn.name}")
                elif ident in callable_by_name:
                    _got = len(_split_call_args(fn.body[m.end():].lstrip())[0])
                    _want = len(callable_by_name[ident].params)
                    if _got != _want:
                        raise StrideError(f"func {fn.name}: function {ident!r} expects {_want} argument(s), got {_got}")
                else:
                    raise StrideError(f"func {fn.name}: unknown function {ident!r}")
            elif ident not in pset:
                raise StrideError(f"func {fn.name}: body may reference only its parameters (found {ident!r}); fields are not visible inside funcs")
    _color = {name: 0 for name in func_by_name}  # 0=white 1=gray 2=black
    def _dfs_func(name: str) -> None:
        _color[name] = 1
        for m in IDENT_RE.finditer(func_by_name[name].body):
            callee = m.group(0)
            if callee in func_by_name and func_by_name[name].body[m.end():].lstrip().startswith("("):
                if _color[callee] == 1:
                    raise StrideError(f"func {name}: recursive call cycle through {callee!r} (funcs must be acyclic)")
                if _color[callee] == 0:
                    _dfs_func(callee)
        _color[name] = 2
    for _fname in func_by_name:
        if _color[_fname] == 0:
            _dfs_func(_fname)
    for kernel in kernels:
        if kernel.entity_name:
            if kernel.entity_name not in entities_by_name:
                raise StrideError(f"kernel {kernel.name}: unknown entity {kernel.entity_name!r}")
            kernel_ent = entities_by_name[kernel.entity_name]
        else:
            kernel_ent = entities[0]
        field_names = {f.name for f in kernel_ent.fields}
        param_names = [p.name for p in kernel.params]
        if len(set(param_names)) != len(param_names):
            raise StrideError(f"kernel {kernel.name}: duplicate parameter name")
        overlap = field_names & set(param_names)
        if overlap:
            raise StrideError(f"kernel {kernel.name}: parameter(s) shadow field(s): {sorted(overlap)}")
        for target, _op, expr, _x in kernel.statements:
            if target not in field_names:
                raise StrideError(f"kernel {kernel.name}: assignment to unknown field {target!r}")
        # Stencil rule: an offset read [i<+->k], k != 0, is only legal
        # on a field this kernel does not write. Otherwise parallel
        # execution would be a Gauss-Seidel-style order dependence,
        # unprovable (and wrong under the parallel loop).
        targets = {t for t, _op, _e, _x in kernel.statements}
        for _target, _op, expr, _x in kernel.statements:
            for m in re.finditer(r"(\w+)\s*\[\s*i\s*([+-])\s*(\d+)\s*\]", expr):
                if int(m.group(3)) != 0 and m.group(1) in targets:
                    raise StrideError(
                        f"kernel {kernel.name}: stencil read {m.group(0)!r} of field "
                        f"{m.group(1)!r} which this kernel writes; use a separate "
                        "output field (Jacobi form) so the parallel loop stays provable"
                    )
        _ecoll = (field_names | set(param_names)) & set(enums)
        if _ecoll:
            raise StrideError(f"kernel {kernel.name}: field/parameter name(s) shadow enum name(s): {sorted(_ecoll)}")
        for target, _op, expr, _x in kernel.statements:
            _espans = _enum_ref_spans(expr, enums, f"kernel {kernel.name}")
            _check_ffi_pointer_args(expr, ffi_by_name, f"kernel {kernel.name}",
                                    {**{f.name: f.type for f in kernel_ent.fields},
                                     **{p.name: p.type for p in kernel.params}})
            _check_void_ffi(expr, ffi_by_name, f"kernel {kernel.name}", allow_whole=True)
            for m in IDENT_RE.finditer(expr):
                if any(_s <= m.start() < _e for _s, _e in _espans):
                    continue
                ident = m.group(0)
                following = expr[m.end():].lstrip()
                if following.startswith("("):
                    if ident in BUILTIN_ARITY:
                        _check_call_arity(expr, m.end(), ident, f"kernel {kernel.name}")
                    elif ident in callable_by_name:
                        _got = len(_split_call_args(following)[0])
                        _want = len(callable_by_name[ident].params)
                        if _got != _want:
                            raise StrideError(f"kernel {kernel.name}: function {ident!r} expects {_want} argument(s), got {_got}")
                    else:
                        raise StrideError(f"kernel {kernel.name}: unknown function {ident!r}")
                elif ident not in field_names and ident not in param_names and ident != "i":
                    raise StrideError(f"kernel {kernel.name}: unknown identifier {ident!r}")
        # Indirect indexing (v1.12): gather reads src[idx[i]] -- always
        # parallel-safe. Scatter writes dst[idx[i]] -- safe only for
        # injective idx (validated at runtime; see gen_validate) and
        # only with '=' to a target the kernel never reads. Gathering
        # through a field this kernel writes is order-dependent, like
        # the stencil rule above.
        field_type_by_name = {f.name: f.type for f in kernel_ent.fields}
        all_exprs = [e for _t, _o, e, _x in kernel.statements]
        used_idents: set[str] = set()
        for e in all_exprs:
            used_idents.update(IDENT_RE.findall(e))
        indirect_reads: list[tuple[str, str]] = []
        for e in all_exprs:
            indirect_reads += re.findall(r"(\w+)\s*\[\s*(\w+)\s*\[\s*i\s*\]\s*\]", e)
        has_stencil = any(re.search(r"\[\s*i\s*[+-]\s*\d+\s*\]", e) for e in all_exprs)
        if (indirect_reads or any(x for _t, _o, _e, x in kernel.statements)) and has_stencil:
            raise StrideError(f"kernel {kernel.name}: indirect indexing cannot be mixed with stencil offsets in one kernel")
        for _src, p in indirect_reads:
            if p not in field_type_by_name:
                raise StrideError(f"kernel {kernel.name}: unknown index field {p!r}")
            if field_type_by_name[p] not in ("i32", "u32"):
                raise StrideError(f"kernel {kernel.name}: index field {p!r} must be i32 or u32 (is {field_type_by_name[p]})")
            if _src in targets:
                raise StrideError(f"kernel {kernel.name}: gathers {_src!r}[{p}[i]] from a field this kernel writes (order-dependent; use a separate output field, Jacobi form)")
            if p in targets:
                raise StrideError(f"kernel {kernel.name}: index field {p!r} is written by this kernel (order-dependent)")
        scatter_targets: set[str] = set()
        for t, op, _e, x in kernel.statements:
            if not x:
                continue
            if x not in field_type_by_name:
                raise StrideError(f"kernel {kernel.name}: unknown index field {x!r}")
            if field_type_by_name[x] not in ("i32", "u32"):
                raise StrideError(f"kernel {kernel.name}: index field {x!r} must be i32 or u32 (is {field_type_by_name[x]})")
            if x == t:
                raise StrideError(f"kernel {kernel.name}: cannot scatter {t!r} through itself")
            if x in targets:
                raise StrideError(f"kernel {kernel.name}: scatter index field {x!r} is written by this kernel (indices must be stable across the call for validation to mean anything)")
            if op != "=":
                raise StrideError(f"kernel {kernel.name}: scatter through {x!r} requires '=' (compound ops read the target)")
            if t in scatter_targets:
                raise StrideError(f"kernel {kernel.name}: multiple scatter statements to {t!r} (use separate kernels)")
            scatter_targets.add(t)
            if t in used_idents:
                raise StrideError(f"kernel {kernel.name}: scatter target {t!r} is read by this kernel (would race)")

    return Program(entity=entities[0], entities=entities, kernels=kernels, funcs=funcs,
                   ffi_funcs=ffis, aliases=aliases, enums=enums)


# --------------------------------------------------------------------------
# Expression rewriting:  vx + dt   ->   vx[i] + dt
# --------------------------------------------------------------------------

NUM_OR_IDENT_RE = re.compile(
    r"(?P<num>\d+(?:\.\d*)?(?:[eE][+-]?\d+)?|\.\d+(?:[eE][+-]?\d+)?)"
    r"|(?P<id>[A-Za-z_]\w*)(?:\s*\[\s*(?:(?P<idx>[A-Za-z_]\w*)\s*\[\s*i\s*\]|i\s*(?:(?P<sign>[+-])\s*(?P<off>\d+))?)\s*\])?"
)


BUILTIN_ARITY = {
    "sqrt": 1, "fabs": 1, "abs": 1, "sin": 1, "cos": 1, "exp": 1, "log": 1,
    "floor": 1, "ceil": 1, "fract": 1, "min": 2, "max": 2, "pow": 2, "clamp": 3,
    "raycast_dist": 7,
}

# Builtins with no direct C name: expanded to expressions before the
# token rewrite (GLSL has native clamp/fract, so they stay name-mapped).
_C_EXPR_FNS = {
    "clamp": lambda a: f"fminf(fmaxf({a[0]}, {a[1]}), {a[2]})",
    "fract": lambda a: f"({a[0]} - floorf({a[0]}))",
}


def _split_call_args(text: str) -> tuple[list[str], int]:
    """Split a parenthesized argument list at text[0]=='('.
    Returns (arg_strings, index just past the closing paren)."""
    assert text.startswith("(")
    args: list[str] = []
    depth = 0
    cur = ""
    for j, ch in enumerate(text):
        if ch == "(":
            depth += 1
            if depth > 1:
                cur += ch
        elif ch == ")":
            depth -= 1
            if depth == 0:
                if cur.strip() or args:
                    args.append(cur.strip())
                return args, j + 1
            cur += ch
        elif ch == "," and depth == 1:
            args.append(cur.strip())
            cur = ""
        elif depth >= 1:
            cur += ch
    raise StrideError("unbalanced parentheses in expression")


def _expand_special_calls(expr: str, templates: dict) -> str:
    """Replace clamp(...)/fract(...) calls with their C templates,
    expanding nested occurrences first. Args are raw source text; the
    normal token rewrite processes the result afterwards."""
    for name, template in templates.items():
        out = ""
        i = 0
        while True:
            m = re.search(rf"\b{name}\s*\(", expr[i:])
            if not m:
                out += expr[i:]
                break
            s = i + m.start()
            e = i + m.end() - 1  # index of '('
            out += expr[i:s]
            args, consumed = _split_call_args(expr[e:])
            args = [_expand_special_calls(a, templates) for a in args]
            out += template(args)
            i = e + consumed
        expr = out
    return expr


def _check_call_arity(expr: str, ident_end: int, ident: str, where: str) -> None:
    rest = expr[ident_end:].lstrip()
    if not rest.startswith("("):
        return
    args, _ = _split_call_args(rest)
    want = BUILTIN_ARITY[ident]
    if len(args) != want:
        raise StrideError(f"{where}: function {ident!r} expects {want} argument(s), got {len(args)}")


def _enum_ref_spans(expr: str, enums: dict[str, dict[str, int]], where: str) -> list[tuple[int, int]]:
    """Spans of Enum.Member references in expr; validates members."""
    spans: list[tuple[int, int]] = []
    for m in ENUM_REF_RE.finditer(expr):
        en, mem = m.group(1), m.group(2)
        if en in enums:
            if mem not in enums[en]:
                raise StrideError(f"{where}: {en}.{mem} is not a member of enum {en!r}")
            spans.append((m.start(), m.end()))
    return spans


def _sub_enum_refs(expr: str, enums: dict[str, dict[str, int]]) -> str:
    """Replace Enum.Member references with integer literals (v1.17)."""
    def _repl(m: re.Match) -> str:
        members = enums.get(m.group(1))
        if members is None:
            return m.group(0)
        if m.group(2) not in members:
            raise StrideError(f"unknown enum member {m.group(1)}.{m.group(2)}")
        return f"({members[m.group(2)]})"
    return ENUM_REF_RE.sub(_repl, expr)


def _check_ffi_pointer_args(expr: str, ffi_by_name: dict, where: str,
                              addr_types: dict[str, str] | None = None) -> None:
    """Pointer parameters of ffi calls take &field/&parameter or 0;
    the address-of operator is legal nowhere else (v1.17)."""
    blank = list(expr)
    for m in IDENT_RE.finditer(expr):
        ident = m.group(0)
        if ident not in ffi_by_name:
            continue
        rest = expr[m.end():].lstrip()
        if not rest.startswith("("):
            continue
        paren_at = m.end() + (len(expr[m.end():]) - len(rest))
        args, consumed = _split_call_args(rest)
        fn = ffi_by_name[ident]
        if len(args) == len(fn.params):
            for idx, (p, a) in enumerate(zip(fn.params, args)):
                astr = a.strip()
                if p.type.startswith("*"):
                    ok = astr == "0" or re.fullmatch(
                        r"&\s*[A-Za-z_]\w*(?:\s*\.\s*[A-Za-z_]\w*)?(?:\s*\[\s*i\s*\])?", astr)
                    if not ok:
                        raise StrideError(
                            f"{where}: ffi {ident!r} argument {idx + 1} ({p.name}: {p.type}) "
                            f"must be &field/&parameter or 0, got {a!r}")
                    elif astr.startswith("&") and addr_types is not None:
                        _am = re.match(r"&\s*([A-Za-z_]\w*)(?:\s*\.\s*([A-Za-z_]\w*))?", astr)
                        _base_ident = (_am.group(2) or _am.group(1)) if _am else ""
                        _actual = addr_types.get(_base_ident)
                        _pbase = p.type[1:]
                        if _actual is not None and _pbase != "void" and _actual != _pbase:
                            raise StrideError(
                                f"{where}: ffi {ident!r} argument {idx + 1}: &{_base_ident} "
                                f"has type *{_actual} but parameter {p.name} wants {p.type}")
                elif astr.startswith("&") and not astr.startswith("&&"):
                    raise StrideError(
                        f"{where}: ffi {ident!r} argument {idx + 1} ({p.name}: {p.type}) "
                        "is not a pointer parameter; & has no meaning here")
        for j in range(paren_at, paren_at + consumed):
            blank[j] = " "
    # Any remaining single & must be binary bitwise-and (operand on
    # its left); a unary & outside an ffi pointer argument is the
    # address-of operator, which Stride does not otherwise have.
    rest_blank = "".join(blank)
    for m in re.finditer(r"(?<!&)&(?!&)", rest_blank):
        prev = rest_blank[:m.start()].rstrip()
        pch = prev[-1] if prev else ""
        if pch and (pch.isalnum() or pch in "_)]"):
            continue
        raise StrideError(f"{where}: '&' (address-of) is only allowed as an ffi pointer argument")


def _check_void_ffi(expr: str, ffi_by_name: dict, where: str, allow_whole: bool) -> None:
    """A void-returning ffi call may only appear as a whole kernel
    statement expression (v1.17); never as a subexpression or in funcs."""
    for m in IDENT_RE.finditer(expr):
        fn = ffi_by_name.get(m.group(0))
        if fn is None or fn.ret_type != "void":
            continue
        rest = expr[m.end():].lstrip()
        if not rest.startswith("("):
            continue
        if allow_whole:
            _args, consumed = _split_call_args(rest)
            paren_at = m.end() + (len(expr[m.end():]) - len(rest))
            if expr[:m.start()].strip() == "" and expr[paren_at + consumed:].strip() == "":
                continue
        raise StrideError(
            f"{where}: ffi {fn.name!r} returns void; call it as a whole statement, "
            "or declare it with a return type and use the value")


def rewrite_expr(expr: str, fields: set[str], params: set[str], prefix: str = "", int_context: bool = False, user_funcs: frozenset[str] = frozenset(), ffi_funcs: frozenset[str] = frozenset(), enums: dict | None = None) -> str:
    def repl(m: re.Match) -> str:
        if m.group("num") is not None:
            tok = m.group("num")
            if ("." in tok or "e" in tok or "E" in tok) and not tok.endswith("f"):
                return tok + "f"
            return tok
        ident = m.group("id")
        rest = expr[m.end():].lstrip()
        if rest.startswith("("):
            if ident in ffi_funcs:
                return ident  # native C function: call by its own name
            if ident in user_funcs:
                return f"stride_fn_{ident}"
            if ident in FUNCTIONS:
                return FUNCTIONS[ident]  # validated during parsing
            return ident  # mapped C builtin emitted by the expansion pass
        if ident in fields:
            if m.group("idx"):
                return f"FLD_{prefix}{ident}(FLD_{prefix}{m.group('idx')}(i))"
            if m.group("off"):
                off = int(m.group("off"))
                if off != 0:
                    return f"FLD_{prefix}{ident}(i{m.group('sign')}{off})"
            return f"FLD_{prefix}{ident}(i)"
        if ident == "i":
            # Bare loop index: (float)i in float contexts (avoids the
            # float-to-unsigned-long conversion trap), exact int64 in
            # integer contexts so e.g. perm[i] = i stays a bijection
            # at any count (float would duplicate indices > 2^24).
            return "(int64_t)i" if int_context else "(float)i"
        return ident  # scalar parameter

    if enums:
        expr = _sub_enum_refs(expr, enums)
    expr = _expand_special_calls(expr, _C_EXPR_FNS)
    return NUM_OR_IDENT_RE.sub(repl, expr)


def default_scalar(name: str, typ: str) -> str:
    """Benchmark harness defaults for kernel scalar parameters."""
    if typ in ("f32", "f16"):
        if name in ("dt", "step", "h"):
            return "0.016f"
        if name in ("drag", "damping"):
            return "0.999f"
        return "1.0f"
    if typ == "f64":
        if name in ("dt", "step", "h"):
            return "0.016"
        if name in ("drag", "damping"):
            return "0.999"
        return "1.0"
    return "1"


# --------------------------------------------------------------------------
# C code generation
# --------------------------------------------------------------------------

def kernel_entity(prog: Program, kernel: Kernel) -> Entity:
    if kernel.entity_name:
        for e in prog.entities:
            if e.name == kernel.entity_name:
                return e
        raise StrideError(f"kernel {kernel.name}: unknown entity {kernel.entity_name!r}")
    return prog.entities[0]


def field_hotness(prog: Program, ent: Entity) -> dict[str, int]:
    """Per-field reference score across kernels bound to `ent`
    (writes count double). Drives layout decisions."""
    scores = {f.name: 0 for f in ent.fields}
    for k in prog.kernels:
        if kernel_entity(prog, k) is not ent:
            continue
        for target, _op, expr, sidx in k.statements:
            scores[target] = scores.get(target, 0) + 2
            if sidx and sidx in scores:
                scores[sidx] += 1
            for w in IDENT_RE.findall(expr):
                if w in scores:
                    scores[w] += 1
    return scores


def kernel_has_scatter(kernel: Kernel) -> bool:
    return any(x for _t, _o, _e, x in kernel.statements)


def kernel_needs_validate(kernel: Kernel) -> bool:
    """Scatter kernels need injectivity checks; gather kernels need
    index bounds checks. Both are cheap O(n) runtime passes emitted
    as gen_validate_<kernel>() (see gen_validate)."""
    if kernel_has_scatter(kernel):
        return True
    return any(
        m
        for _t, _o, e, _x in kernel.statements
        for m in re.findall(r"\w+\s*\[\s*\w+\s*\[\s*i\s*\]\s*\]", e)
    )


def gen_kernel(kernel: Kernel, prog: Program, lib_mode: bool = False) -> str:
    ent = kernel_entity(prog, kernel)
    prefix = ent.name + "_"
    count_var = f"g_{ent.name}_count"
    field_set = {f.name for f in ent.fields}
    param_set = {p.name for p in kernel.params}
    field_types = {f.name: f.type for f in ent.fields}

    referenced: set[str] = set()
    for target, _op, expr, sidx in kernel.statements:
        referenced.add(target)
        if sidx:
            referenced.add(sidx)
        referenced.update(w for w in IDENT_RE.findall(expr) if w in field_set)

    signature = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in kernel.params)
    hot_names = {n for n, s in field_hotness(prog, ent).items() if s > 0}
    _kprefix = "static " if lib_mode else ""
    _kname = f"kernel_{kernel.name}_impl" if lib_mode else f"kernel_{kernel.name}"
    out = [f"{_kprefix}void {_kname}({signature}) {{"]
    for f in ent.fields:
        if f.name in referenced:
            if f.name in hot_names:
                out.append("#if STRIDE_LAYOUT != 2")
                out.append(f"    {C_TYPES[f.type]} *restrict {f.name} = g_{prefix}{f.name};")
                out.append("#endif")
            else:
                out.append(f"    {C_TYPES[f.type]} *restrict {f.name} = g_{prefix}{f.name};")
    if gpu_eligible(prog, kernel):
        kargs = ", ".join(p.name for p in kernel.params)
        out.append("#ifdef STRIDE_GPU_COMPUTE")
        out.append(f"    if (stride_gpu_compute_available() && gpu_exec_{kernel.name}({kargs})) return;")
        out.append("#endif")
    _greads, _gwrites = kernel_gpu_sync_fields(prog, kernel)
    if _greads:
        out.append("#ifdef STRIDE_GPU_COMPUTE")
        out.append(f"    gpu_before_cpu_{kernel.name}();")
        out.append("#endif")
    if kernel_needs_validate(kernel):
        # After the sync above, so index fields are fresh even when
        # resident on the GPU. Scatter kernels never take the GPU
        # path (gpu_eligible: False), so this always runs for them;
        # GPU-executed gathers skip it (GLSL texelFetch OOB reads 0).
        out.append(f"    gen_validate_{kernel.name}();")
    # Stencil halo: offset reads [i<+->k] shrink the loop domain; the
    # K border elements on each side are left untouched by the kernel.
    # The bound is computed before the pragma (it must directly
    # precede the for) and kept canonical (i < hi) for omp simd.
    halo = kernel_halo(kernel)
    if halo:
        out.append(f"    size_t stride_hi = {count_var} > {2 * halo} ? {count_var} - {halo} : {halo};")
    stmts: list[str] = []
    for target, op, expr, sidx in kernel.statements:
        rewritten = rewrite_expr(expr, field_set, param_set, prefix,
                                 field_types[target] in ("i32", "i64", "u32", "u64"),
                                 {f.name for f in prog.funcs},
                                 {f.name for f in prog.ffi_funcs}, prog.enums)
        dst = f"FLD_{prefix}{sidx}(i)" if sidx else "i"
        _void_call = any(_fn.ret_type == "void" and re.match(rf"^{re.escape(_fn.name)}\s*\(", expr.strip()) for _fn in prog.ffi_funcs)
        if _void_call and op == "=":
            stmt = f"{rewritten};"
        elif op == "=":
            stmt = f"FLD_{prefix}{target}({dst}) = {rewritten};"
        else:
            stmt = f"FLD_{prefix}{target}({dst}) {op} {rewritten};"
        stmts.append(stmt)
    lo_expr = str(halo)
    hi_expr = "stride_hi" if halo else count_var
    # Tiled form (STRIDE_TILE > 0): OpenMP-parallel over cache tiles,
    # simd within a tile. Untiled form keeps the single combined pragma.
    out.append("#if STRIDE_TILE > 0")
    out.append("#if defined(STRIDE_PARALLEL)")
    out.append("#pragma omp parallel for schedule(static)")
    out.append("#endif")
    out.append(f"    for (size_t sbase = {lo_expr}; sbase < {hi_expr}; sbase += STRIDE_TILE) {{")
    out.append(f"        size_t stend = sbase + STRIDE_TILE < {hi_expr} ? sbase + STRIDE_TILE : {hi_expr};")
    out.append("#if defined(STRIDE_SIMD)")
    out.append("#pragma omp simd")
    out.append("#endif")
    out.append("        for (size_t i = sbase; i < stend; i++) {")
    for stmt in stmts:
        out.append(f"            {stmt}")
    out.append("        }")
    out.append("    }")
    out.append("#else")
    out.append("#if defined(STRIDE_PARALLEL) && defined(STRIDE_SIMD)")
    out.append("#pragma omp parallel for simd schedule(static)")
    out.append("#elif defined(STRIDE_PARALLEL)")
    out.append("#pragma omp parallel for schedule(static)")
    out.append("#elif defined(STRIDE_SIMD)")
    out.append("#pragma omp simd")
    out.append("#endif")
    # NOTE: unrolling is requested via compiler flags (Variant.compiler_flags),
    # not a pragma -- GCC forbids stacking a GCC unroll pragma with an OpenMP simd pragma.
    if halo:
        out.append(f"    for (size_t i = {halo}; i < stride_hi; i++) {{")
    else:
        out.append(f"    for (size_t i = 0; i < {count_var}; i++) {{")
    for stmt in stmts:
        out.append(f"        {stmt}")
    out.append("    }")
    out.append("#endif")
    if _gwrites:
        out.append("#ifdef STRIDE_GPU_COMPUTE")
        out.append(f"    gpu_after_cpu_{kernel.name}();")
        out.append("#endif")
    out.append("}")
    _ = field_types  # (kept for future type-directed codegen)
    return "\n".join(out)



# --------------------------------------------------------------------------
# GPU offload codegen (transform-feedback map kernels, ES 3.0)
# --------------------------------------------------------------------------

GPU_TYPES = {"f32", "i32", "u32"}
GLSL_SAMPLER = {"f32": "sampler2D", "i32": "isampler2D", "u32": "usampler2D"}
GLSL_IFMT = {"f32": "GL_R32F", "i32": "GL_R32I", "u32": "GL_R32UI"}
GLSL_FMT = {"f32": "GL_RED", "i32": "GL_RED_INTEGER", "u32": "GL_RED_INTEGER"}
GLSL_GTYPE = {"f32": "GL_FLOAT", "i32": "GL_INT", "u32": "GL_UNSIGNED_INT"}
GLSL_CTYPE = {"f32": "float", "i32": "int", "u32": "uint"}
GLSL_FN = {"sqrt": "sqrt", "fabs": "abs", "sin": "sin", "cos": "cos", "exp": "exp", "log": "log", "abs": "abs", "min": "min", "max": "max", "raycast_dist": "stride_raycast_dist",
    "clamp": "clamp", "fract": "fract", "floor": "floor", "ceil": "ceil", "pow": "pow"}
GLSL_ZERO = {"f32": "0.0", "i32": "0", "u32": "0u"}
GLSL_UNIFORM_FN = {"f32": "glUniform1f", "i32": "glUniform1i", "u32": "glUniform1ui"}


def kernel_halo(kernel: Kernel) -> int:
    halo = 0
    for _t, _o, expr, _x in kernel.statements:
        for m in re.finditer(r"\[\s*i\s*[+-]\s*(\d+)\s*\]", expr):
            halo = max(halo, int(m.group(1)))
    return halo


def kernel_field_access(kernel: Kernel, ent: Entity) -> tuple[list[Field], list[Field]]:
    """(read fields in declaration order, written fields in first-use order)."""
    names = {f.name for f in ent.fields}
    read: set[str] = set()
    written: list[str] = []
    for target, op, expr, _x in kernel.statements:
        if target not in written:
            written.append(target)
        if op != "=":
            read.add(target)
        if _x:
            read.add(_x)
        read.update(w for w in IDENT_RE.findall(expr) if w in names)
    reads = [f for f in ent.fields if f.name in read]
    by_name = {f.name: f for f in ent.fields}
    writes = [by_name[n] for n in written]
    return reads, writes


def scatter_gather_info(prog: Program, kernel: Kernel) -> str | None:
    """Index field name when `kernel` is a single plain-assignment
    scatter whose index field no kernel writes -- the GPU-lowerable
    form (S8): the validator proves the bijection, the CPU inverts
    it once per generation, and the TF shader gathers at inv[j].
    Multi-statement / accumulate scatters stay CPU-only."""
    if len(kernel.statements) != 1:
        return None
    _t, op, _e, sidx = kernel.statements[0]
    if not sidx or op != "=":
        return None
    ent = kernel_entity(prog, kernel)
    for kk in prog.kernels:
        if kernel_entity(prog, kk).name != ent.name:
            continue
        for t, _o, _e2, _x in kk.statements:
            if t == sidx:
                return None
    idx_field = next((f for f in ent.fields if f.name == sidx), None)
    if idx_field is None or idx_field.type not in ("i32", "u32"):
        return None
    return sidx


def gpu_eligible(prog: Program, kernel: Kernel) -> bool:
    if any(re.search(r"\braycast_dist\s*\(", e) for _t, _o, e, _x in kernel.statements):
        return False  # grid hook is a host/CPU facility (weak symbol)
    _ffi_names = {f.name for f in prog.ffi_funcs}
    if _ffi_names:
        _fbn = {f.name: f for f in prog.funcs}
        _stack = [e for _t, _o, e, _x in kernel.statements]
        _seen: set[str] = set()
        while _stack:
            _e = _stack.pop()
            if any(re.search(rf"\b{re.escape(_n)}\s*\(", _e) for _n in _ffi_names):
                return False  # ffi calls are host C code: CPU path only
            for _m in IDENT_RE.finditer(_e):
                _id = _m.group(0)
                if _id in _fbn and _id not in _seen and _e[_m.end():].lstrip().startswith("("):
                    _seen.add(_id)
                    _stack.append(_fbn[_id].body)
    if kernel_has_scatter(kernel) and scatter_gather_info(prog, kernel) is None:
        return False  # TF writes positionally; only the gather-lowered form runs
    ent = kernel_entity(prog, kernel)
    reads, writes = kernel_field_access(kernel, ent)
    if any(f.type not in GPU_TYPES for f in reads + writes):
        return False
    if any(p.type not in GPU_TYPES for p in kernel.params):
        return False
    return True


_NUM_F_RE = re.compile(r"^(\d+\.\d*|\.\d+|\d+)([eE][+-]?\d+)?([fF])?$")


def glsl_num(tok: str, float_only: bool) -> str:
    m = _NUM_F_RE.match(tok)
    if not m:
        return tok
    core = m.group(1) + (m.group(2) or "")
    if float_only and "." not in core and "e" not in core and "E" not in core:
        core += ".0"
    return core


def rewrite_expr_glsl(expr: str, fields: set[str], params: set[str], float_only: bool, user_funcs: frozenset[str] = frozenset(), enums: dict | None = None) -> str:
    def repl(m: re.Match) -> str:
        if m.group("num") is not None:
            return glsl_num(m.group("num"), float_only)
        ident = m.group("id")
        rest = expr[m.end():].lstrip()
        if rest.startswith("("):
            if ident in user_funcs:
                return f"stride_fn_{ident}"
            return GLSL_FN[ident]  # validated during parsing
        if ident in fields:
            if m.group("idx"):
                return f"rd_{ident}(int(rd_{m.group('idx')}(i)))"  # u32 index -> int param
            if m.group("off") and int(m.group("off")) != 0:
                return f"rd_{ident}(i{m.group('sign')}{int(m.group('off'))})"
            return f"rd_{ident}(i)"
        if ident == "i":
            return "float(i)" if float_only else "i"
        return ident

    if enums:
        expr = _sub_enum_refs(expr, enums)
    return NUM_OR_IDENT_RE.sub(repl, expr)


def gen_glsl_kernel(kernel: Kernel, prog: Program, sg_index: str | None = None) -> str:
    ent = kernel_entity(prog, kernel)
    reads, writes = kernel_field_access(kernel, ent)
    read_names = {f.name for f in reads}
    write_names = {f.name for f in writes}
    # Every written field also gets a texture: the border branch of
    # the shader must pass through the field's current values (the
    # PBO store overwrites the whole texture, borders included --
    # writing zeroes there would corrupt CPU semantics where borders
    # are untouched by the kernel).
    tex_fields = [f for f in ent.fields if f.name in read_names or f.name in write_names]
    field_set = {f.name for f in ent.fields}
    param_set = {p.name for p in kernel.params}
    float_only = all(f.type == "f32" for f in reads + writes) and all(
        p.type == "f32" for p in kernel.params
    )
    gl: list[str] = ["#version 300 es", "precision highp float;"]
    for f in tex_fields:
        # highp on samplers is essential: sampler2D defaults to lowp
        # precision, which on some stacks (Mesa llvmpipe) makes
        # texelFetch return fp16-rounded values; integer samplers
        # require some precision qualifier to compile at all.
        prec = "highp "
        gl.append(f"uniform {prec}{GLSL_SAMPLER[f.type]} u_{f.name};")
    for p in kernel.params:
        gl.append(f"uniform {GLSL_CTYPE[p.type]} {p.name};")
    gl.append("uniform int u_W;")
    gl.append("uniform int u_lo;")
    gl.append("uniform int u_hi;")
    for f in writes:
        gl.append(f"out {GLSL_CTYPE[f.type]} o_{f.name};")
    for f in tex_fields:
        gl.append(
            f"{GLSL_CTYPE[f.type]} rd_{f.name}(int j) "
            f"{{ return texelFetch(u_{f.name}, ivec2(j % u_W, j / u_W), 0).r; }}"
        )
    if sg_index is not None:
        gl.append("uniform highp usampler2D u_inv;")
        gl.append("int rd_inv(int j) { return int(texelFetch(u_inv, ivec2(j % u_W, j / u_W), 0).r); }")
    _func_by_name = {f.name: f for f in prog.funcs}
    _used_funcs: list[UserFunc] = []
    _seen_funcs: set[str] = set()
    def _visit_func(fname: str) -> None:
        if fname in _seen_funcs or fname not in _func_by_name:
            return
        _seen_funcs.add(fname)
        _fn = _func_by_name[fname]
        for _m in IDENT_RE.finditer(_fn.body):
            if _fn.body[_m.end():].lstrip().startswith("("):
                _visit_func(_m.group(0))
        _used_funcs.append(_fn)
    for _t, _o, _e, _x in kernel.statements:
        for _m in IDENT_RE.finditer(_e):
            if _e[_m.end():].lstrip().startswith("("):
                _visit_func(_m.group(0))
    for _fn in _used_funcs:
        _sig = ", ".join(f"{GLSL_CTYPE[p.type]} {p.name}" for p in _fn.params)
        _fonly = _fn.ret_type == "f32" and all(p.type == "f32" for p in _fn.params)
        _body = rewrite_expr_glsl(_fn.body, set(), {p.name for p in _fn.params}, _fonly, set(_func_by_name), prog.enums)
        gl.append(f"{GLSL_CTYPE[_fn.ret_type]} stride_fn_{_fn.name}({_sig}) {{ return {_body}; }}")
    gl.append("void main() {")
    gl.append("    int i = gl_VertexID;")
    gl.append("    if (i < u_lo || i >= u_hi) {")
    for f in writes:
        gl.append(f"        o_{f.name} = rd_{f.name}(i);")
    gl.append("        return;")
    gl.append("    }")
    if sg_index is not None:
        gl.append("    i = rd_inv(i);  /* scatter lowered to gather: source index */")
    for target, op, expr, _x in kernel.statements:
        e = rewrite_expr_glsl(expr, field_set, param_set, float_only, {f.name for f in prog.funcs}, prog.enums)
        if op == "=":
            gl.append(f"    o_{target} = {e};")
        else:
            gl.append(f"    o_{target} = rd_{target}(i) {op[0]} ({e});")
    gl.append("}")
    return "\n".join(gl) + "\n"


def _glsl_user_funcs(kernel: Kernel, prog: Program) -> list[str]:
    """stride_fn_* helper definitions for the user funcs a kernel uses
    (shared by the GLSL ES and Vulkan compute generators)."""
    func_by_name = {f.name: f for f in prog.funcs}
    used: list[UserFunc] = []
    seen: set[str] = set()

    def visit(fname: str) -> None:
        if fname in seen or fname not in func_by_name:
            return
        seen.add(fname)
        fn = func_by_name[fname]
        for m in IDENT_RE.finditer(fn.body):
            if fn.body[m.end():].lstrip().startswith("("):
                visit(m.group(0))
        used.append(fn)

    for _t, _o, e, _x in kernel.statements:
        for m in IDENT_RE.finditer(e):
            if e[m.end():].lstrip().startswith("("):
                visit(m.group(0))
    out: list[str] = []
    for fn in used:
        sig = ", ".join(f"{GLSL_CTYPE[p.type]} {p.name}" for p in fn.params)
        fonly = fn.ret_type == "f32" and all(p.type == "f32" for p in fn.params)
        body = rewrite_expr_glsl(fn.body, set(), {p.name for p in fn.params}, fonly, set(func_by_name), prog.enums)
        out.append(f"{GLSL_CTYPE[fn.ret_type]} stride_fn_{fn.name}({sig}) {{ return {body}; }}")
    return out


def gen_glsl_compute_kernel(kernel: Kernel, prog: Program, sg_index: str | None = None) -> str:
    """GLSL 450 compute shader for the Vulkan backend: one SSBO per
    accessed field, push-constant scalars. Per-thread semantics are
    sequential exactly like the CPU loop (a write is visible to later
    statements in the same thread), so checksums stay bit-identical."""
    ent = kernel_entity(prog, kernel)
    reads, writes = kernel_field_access(kernel, ent)
    read_names = {f.name for f in reads}
    write_names = {f.name for f in writes}
    buf_fields = [f for f in ent.fields if f.name in read_names or f.name in write_names]
    field_set = {f.name for f in ent.fields}
    param_set = {p.name for p in kernel.params}
    float_only = all(f.type == "f32" for f in reads + writes) and all(
        p.type == "f32" for p in kernel.params
    )
    gl: list[str] = ["#version 450", "layout(local_size_x = 64) in;"]
    for bi, f in enumerate(buf_fields):
        ct = GLSL_CTYPE[f.type]
        gl.append(f"layout(std430, binding = {bi}) buffer Buf_{f.name} {{")
        gl.append(f"    {ct} fld_{f.name}[];")
        gl.append(f"}} b_{f.name};")
        gl.append(f"{ct} rd_{f.name}(int j) {{ return b_{f.name}.fld_{f.name}[j]; }}")
        gl.append(f"void wr_{f.name}(int j, {ct} v) {{ b_{f.name}.fld_{f.name}[j] = v; }}")
    if sg_index is not None:
        gl.append(f"layout(std430, binding = {len(buf_fields)}) buffer Buf_inv {{ uint fld_inv[]; }} b_inv;")
        gl.append("int rd_inv(int j) { return int(b_inv.fld_inv[j]); }")
    gl.append("layout(push_constant) uniform Push {")
    for p in kernel.params:
        gl.append(f"    {GLSL_CTYPE[p.type]} {p.name};")
    gl.append("    int u_lo;")
    gl.append("    int u_hi;")
    gl.append("} pc;")
    gl.extend(_glsl_user_funcs(kernel, prog))
    gl.append("void main() {")
    gl.append("    int i = int(gl_GlobalInvocationID.x);")
    for p in kernel.params:
        gl.append(f"    {GLSL_CTYPE[p.type]} {p.name} = pc.{p.name};")
    gl.append("    if (i < pc.u_lo || i >= pc.u_hi) return;")
    if sg_index is not None:
        gl.append("    i = rd_inv(i);  /* scatter lowered to gather: source index */")
    for target, op, expr, _x in kernel.statements:
        e = rewrite_expr_glsl(expr, field_set, param_set, float_only, {f.name for f in prog.funcs}, prog.enums)
        if op == "=":
            gl.append(f"    wr_{target}(i, {e});")
        else:
            gl.append(f"    wr_{target}(i, rd_{target}(i) {op[0]} ({e}));")
    gl.append("}")
    return "\n".join(gl) + "\n"


def _spv_words(src: str, kernel_name: str) -> list[int]:
    """Compile a GLSL compute shader to SPIR-V words with
    glslangValidator (found via $GLSLANG_VALIDATOR or PATH)."""
    exe = (os.environ.get("GLSLANG_VALIDATOR") or shutil.which("glslangValidator")
           or shutil.which("glslang"))
    if not exe:
        raise StrideError(
            "--vulkan needs glslangValidator to compile compute shaders to "
            "SPIR-V (install glslang-tools, or set "
            "GLSLANG_VALIDATOR=/path/to/glslangValidator)")
    with tempfile.TemporaryDirectory() as td:
        cpath = os.path.join(td, "k.comp")
        spath = os.path.join(td, "k.spv")
        Path(cpath).write_text(src)
        r = subprocess.run([exe, "-V", cpath, "-o", spath],
                           capture_output=True, text=True)
        if r.returncode != 0:
            raise StrideError(
                f"--vulkan: glslangValidator failed for kernel {kernel_name}:\n"
                f"{(r.stderr or r.stdout).strip()[:2000]}")
        data = Path(spath).read_bytes()
    if len(data) % 4:
        data += b"\0" * (4 - len(data) % 4)
    return list(struct.unpack(f"<{len(data) // 4}I", data))


GPU_KIND = {"f32": 0, "i32": 1, "u32": 2}  # stride_gpu_tex_fetch kinds


def gen_gpu_state_vulkan(prog: Program) -> str:
    """Vulkan twin of gen_gpu_state: identical validity-flag protocol
    (gpu_tvalid_*/gpu_cdirty_*, gpu_sync_all) over StrideVkBuf SSBOs."""
    out: list[str] = []
    out.append("#ifdef STRIDE_GPU_COMPUTE")
    out.append("/* GPU-resident field state (Vulkan): SSBOs hold the current")
    out.append(" * values; CPU arrays may lag (gpu_cdirty) until a sync point. */")
    out.append("static void *gpu_scratch = NULL;")
    out.append("static size_t gpu_scratch_cap = 0;")
    out.append("static int gpu_scratch_reserve(size_t bytes) {")
    out.append("    if (bytes <= gpu_scratch_cap) return 1;")
    out.append("    void *p = realloc(gpu_scratch, bytes);")
    out.append("    if (!p) return 0;")
    out.append("    gpu_scratch = p;")
    out.append("    gpu_scratch_cap = bytes;")
    out.append("    return 1;")
    out.append("}")
    sync_calls: list[str] = []
    for ent in prog.entities:
        prefix = ent.name + "_"
        for f in ent.fields:
            if f.type not in GPU_TYPES:
                continue
            ct = C_TYPES[f.type]
            tex = f"gpu_tex_{ent.name}_{f.name}"
            tv = f"gpu_tvalid_{ent.name}_{f.name}"
            cd = f"gpu_cdirty_{ent.name}_{f.name}"
            out.append(f"static StrideVkBuf {tex};")
            out.append(f"static int {tv} = 0;  /* buffer holds current values */")
            out.append(f"static int {cd} = 0;  /* CPU array is stale vs buffer */")
            out.append(f"static int gpu_ensure_tex_{ent.name}_{f.name}(void) {{")
            out.append(f"    size_t count = g_{ent.name}_count;")
            out.append(f"    if ({tv} && {tex}.count == count) return 1;")
            out.append("    if (count == 0) return 1;")
            out.append("#if STRIDE_LAYOUT == 2")
            out.append(f"    if (!gpu_scratch_reserve(count * sizeof({ct}))) return 0;")
            out.append(f"    for (size_t i = 0; i < count; i++) (({ct} *)gpu_scratch)[i] = FLD_G_{prefix}{f.name}(i);")
            out.append(f"    if (!stride_vk_buf_upload(&{tex}, count, sizeof({ct}), gpu_scratch)) return 0;")
            out.append("#else")
            out.append(f"    if (!stride_vk_buf_upload(&{tex}, count, sizeof({ct}), g_{prefix}{f.name})) return 0;")
            out.append("#endif")
            out.append(f"    {tv} = 1;")
            out.append("    return 1;")
            out.append("}")
            out.append(f"static void gpu_download_{ent.name}_{f.name}(void) {{")
            out.append(f"    if (!{cd}) return;")
            out.append(f"    size_t count = g_{ent.name}_count;")
            out.append("    if (count == 0) { " + cd + " = 0; return; }")
            out.append(f"    if (!gpu_scratch_reserve(count * sizeof({ct})) || !stride_vk_buf_fetch(&{tex}, count, sizeof({ct}), gpu_scratch)) {{")
            out.append(f'        fprintf(stderr, "[stride-vk] download failed for {ent.name}.{f.name}\\n");')
            out.append("        exit(1);")
            out.append("    }")
            out.append("#if STRIDE_LAYOUT == 2")
            out.append(f"    for (size_t i = 0; i < count; i++) FLD_G_{prefix}{f.name}(i) = (({ct} *)gpu_scratch)[i];")
            out.append("#else")
            out.append(f"    memcpy(g_{prefix}{f.name}, gpu_scratch, count * sizeof({ct}));")
            out.append("#endif")
            out.append(f"    {cd} = 0;")
            out.append("}")
            sync_calls.append(f"    gpu_download_{ent.name}_{f.name}();")
    out.append("static void gpu_sync_all(void) {")
    out.extend(sync_calls)
    out.append("}")
    out.append("#endif")
    return "\n".join(out)


def gen_gpu_state(prog: Program) -> str:
    """Program-scope GPU-resident field state: per-field textures plus
    validity flags, with ensure/download helpers and gpu_sync_all()."""
    out: list[str] = []
    out.append("#ifdef STRIDE_GPU_COMPUTE")
    out.append("/* GPU-resident field state (v1.12): textures hold the current")
    out.append(" * values; CPU arrays may lag (gpu_cdirty) until a sync point. */")
    out.append("static void *gpu_scratch = NULL;")
    out.append("static size_t gpu_scratch_cap = 0;")
    out.append("static int gpu_scratch_reserve(size_t bytes) {")
    out.append("    if (bytes <= gpu_scratch_cap) return 1;")
    out.append("    void *p = realloc(gpu_scratch, bytes);")
    out.append("    if (!p) return 0;")
    out.append("    gpu_scratch = p;")
    out.append("    gpu_scratch_cap = bytes;")
    out.append("    return 1;")
    out.append("}")
    sync_calls: list[str] = []
    for ent in prog.entities:
        prefix = ent.name + "_"
        for f in ent.fields:
            if f.type not in GPU_TYPES:
                continue
            ct = C_TYPES[f.type]
            tex = f"gpu_tex_{ent.name}_{f.name}"
            tv = f"gpu_tvalid_{ent.name}_{f.name}"
            cd = f"gpu_cdirty_{ent.name}_{f.name}"
            out.append(f"static StrideGpuTex {tex};")
            out.append(f"static int {tv} = 0;  /* texture holds current values */")
            out.append(f"static int {cd} = 0;  /* CPU array is stale vs texture */")
            out.append(f"static int gpu_ensure_tex_{ent.name}_{f.name}(void) {{")
            out.append(f"    size_t count = g_{ent.name}_count;")
            out.append(f"    if ({tv} && {tex}.count == count) return 1;")
            out.append("    if (count == 0) return 1;")
            out.append("#if STRIDE_LAYOUT == 2")
            out.append(f"    if (!gpu_scratch_reserve(count * sizeof({ct}))) return 0;")
            out.append(f"    for (size_t i = 0; i < count; i++) (({ct} *)gpu_scratch)[i] = FLD_G_{prefix}{f.name}(i);")
            out.append(f"    if (!stride_gpu_tex_upload(&{tex}, count, {GLSL_IFMT[f.type]}, {GLSL_FMT[f.type]}, {GLSL_GTYPE[f.type]}, gpu_scratch)) return 0;")
            out.append("#else")
            out.append(f"    if (!stride_gpu_tex_upload(&{tex}, count, {GLSL_IFMT[f.type]}, {GLSL_FMT[f.type]}, {GLSL_GTYPE[f.type]}, g_{prefix}{f.name})) return 0;")
            out.append("#endif")
            out.append(f"    {tv} = 1;")
            out.append("    return 1;")
            out.append("}")
            out.append(f"static void gpu_download_{ent.name}_{f.name}(void) {{")
            out.append(f"    if (!{cd}) return;")
            out.append(f"    size_t count = g_{ent.name}_count;")
            out.append("    if (count == 0) { " + cd + " = 0; return; }")
            out.append("    int W = stride_gpu_tex_w(count);")
            out.append("    size_t WH = (size_t)W * ((count + (size_t)W - 1) / (size_t)W);")
            out.append(f"    if (!gpu_scratch_reserve(WH * sizeof({ct})) || !stride_gpu_tex_fetch(&{tex}, {GPU_KIND[f.type]}, gpu_scratch)) {{")
            out.append(f"        fprintf(stderr, \"[stride-gpu] download failed for {ent.name}.{f.name}\\n\");")
            out.append("        exit(1);")
            out.append("    }")
            out.append("#if STRIDE_LAYOUT == 2")
            out.append(f"    for (size_t i = 0; i < count; i++) FLD_G_{prefix}{f.name}(i) = (({ct} *)gpu_scratch)[i];")
            out.append("#else")
            out.append(f"    memcpy(g_{prefix}{f.name}, gpu_scratch, count * sizeof({ct}));")
            out.append("#endif")
            out.append(f"    {cd} = 0;")
            out.append("}")
            sync_calls.append(f"    gpu_download_{ent.name}_{f.name}();")
    out.append("static void gpu_sync_all(void) {")
    out.extend(sync_calls)
    out.append("}")
    out.append("#endif")
    return "\n".join(out)


def kernel_gpu_sync_fields(prog: Program, kernel: Kernel) -> tuple[list[Field], list[Field]]:
    """(GPU-typed read fields, GPU-typed written fields) of a kernel --
    the fields CPU execution must sync around GPU-resident state."""
    ent = kernel_entity(prog, kernel)
    reads, writes = kernel_field_access(kernel, ent)
    return ([f for f in reads if f.type in GPU_TYPES],
            [f for f in writes if f.type in GPU_TYPES])


def gen_gpu_cpu_sync(kernel: Kernel, prog: Program) -> str:
    """before_cpu: download GPU-dirty read fields; after_cpu: invalidate
    textures of fields the CPU loop is about to write."""
    ent = kernel_entity(prog, kernel)
    greads, gwrites = kernel_gpu_sync_fields(prog, kernel)
    if not greads and not gwrites:
        return ""
    out: list[str] = ["#ifdef STRIDE_GPU_COMPUTE"]
    if greads:
        out.append(f"static void gpu_before_cpu_{kernel.name}(void) {{")
        for f in greads:
            out.append(f"    gpu_download_{ent.name}_{f.name}();")
        out.append("}")
    if gwrites:
        out.append(f"static void gpu_after_cpu_{kernel.name}(void) {{")
        for f in gwrites:
            out.append(f"    gpu_tvalid_{ent.name}_{f.name} = 0;")
            out.append(f"    gpu_cdirty_{ent.name}_{f.name} = 0;")
        out.append("}")
    out.append("#endif")
    return "\n".join(out)


def gen_gpu_exec_vulkan(kernel: Kernel, prog: Program) -> str:
    """Vulkan twin of gen_gpu_exec: same fallback contract (return 0
    before dispatch -> CPU loop), compute dispatch via SSBOs. SPIR-V
    is compiled now (glslangValidator) and embedded as words."""
    ent = kernel_entity(prog, kernel)
    reads, writes = kernel_field_access(kernel, ent)
    read_names = {f.name for f in reads}
    sg = scatter_gather_info(prog, kernel)
    halo = 0 if sg else kernel_halo(kernel)
    signature = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in kernel.params)
    tex_fields = [f for f in ent.fields if f.name in read_names or f.name in {w.name for w in writes}]
    nbind = len(tex_fields) + (1 if sg is not None else 0)
    words = _spv_words(gen_glsl_compute_kernel(kernel, prog, sg), kernel.name)
    rows = []
    for _i in range(0, len(words), 8):
        rows.append("    " + ", ".join(f"0x{_w:08x}u" for _w in words[_i:_i + 8]))
    out: list[str] = []
    out.append("#ifdef STRIDE_GPU_COMPUTE")
    out.append(f"static const unsigned int STRIDE_GPU_SPV_{kernel.name}[] = {{")
    out.append(",\n".join(rows))
    out.append("};")
    out.append(f"static const unsigned int STRIDE_GPU_SPV_{kernel.name}_WORDS = {len(words)}u;")
    out.append("struct StrideVkPush_" + kernel.name + " {")
    for p in kernel.params:
        out.append(f"    {C_TYPES[p.type]} {p.name};")
    out.append("    int u_lo;")
    out.append("    int u_hi;")
    out.append("};")
    out.append(f"static int gpu_exec_{kernel.name}({signature}) {{")
    out.append("    static StrideVkPipe pipe;")
    out.append("    static int pipe_failed = 0;")
    out.append(f"    size_t count = g_{ent.name}_count;")
    out.append("    if (count == 0) return 1;")
    out.append("    if (count > 0x7fffffffu) return 0;")
    if sg is not None:
        _pfx = ent.name + "_"
        out.append(f"    gen_validate_{kernel.name}();  /* bijection proof before inverting */")
        out.append("    static StrideVkBuf inv_vkbuf;")
        out.append("    static uint32_t *inv_buf = 0;")
        out.append("    static size_t inv_cap = 0, inv_n = 0;")
        out.append("    static uint64_t inv_gen = 0;")
        out.append(f"    if (inv_gen != g_stride_gen_{ent.name}_{sg} || inv_n != count) {{")
        out.append("        if (count > inv_cap) { uint32_t *nb = (uint32_t *)realloc(inv_buf, count * sizeof(uint32_t)); if (!nb) return 0; inv_buf = nb; inv_cap = count; }")
        out.append(f"        for (size_t i = 0; i < count; i++) inv_buf[(size_t)FLD_G_{_pfx}{sg}(i)] = (uint32_t)i;")
        out.append("        if (!stride_vk_buf_upload(&inv_vkbuf, count, sizeof(uint32_t), inv_buf)) return 0;")
        out.append(f"        inv_gen = g_stride_gen_{ent.name}_{sg}; inv_n = count;")
        out.append("    }")
    out.append("    if (pipe_failed) return 0;  /* pipeline build failed before: stay on CPU */")
    out.append(f"    if (!pipe.pipe) {{")
    out.append(f"        if (!stride_vk_make_pipeline(&pipe, STRIDE_GPU_SPV_{kernel.name}, STRIDE_GPU_SPV_{kernel.name}_WORDS, {nbind}, (uint32_t)sizeof(struct StrideVkPush_{kernel.name}))) {{ pipe_failed = 1; return 0; }}")
    out.append("    }")
    for f in tex_fields:
        out.append(f"    if (!gpu_ensure_tex_{ent.name}_{f.name}()) return 0;")
    _bufs = ", ".join(f"&gpu_tex_{ent.name}_{f.name}" for f in tex_fields)
    if sg is not None:
        _bufs += ", &inv_vkbuf"
    out.append(f"    StrideVkBuf *bufs[] = {{ {_bufs} }};")
    out.append(f"    struct StrideVkPush_{kernel.name} pushv;")
    for p in kernel.params:
        out.append(f"    pushv.{p.name} = {p.name};")
    out.append(f"    pushv.u_lo = {halo};")
    if halo:
        out.append(f"    int hi = count > {2 * halo} ? (int)(count - {halo}) : {halo};")
    else:
        out.append("    int hi = (int)count;")
    out.append("    pushv.u_hi = hi;")
    out.append(f"    if (!stride_vk_dispatch(&pipe, bufs, {nbind}, &pushv, (uint32_t)sizeof(pushv), (uint32_t)((hi + 63) / 64))) return 0;")
    for f in writes:
        out.append(f"    gpu_tvalid_{ent.name}_{f.name} = 1;")
        out.append(f"    gpu_cdirty_{ent.name}_{f.name} = 1;")
    out.append("    return 1;")
    out.append("}")
    out.append("#endif")
    return "\n".join(out)


def gen_gpu_exec(kernel: Kernel, prog: Program) -> str:
    """GPU-resident wrapper: ensure read textures are uploaded, dispatch,
    then copy TF output buffers straight into the field textures (PBO
    store) -- CPU arrays stay stale (flagged) until a sync point.
    Returns 1 when the GPU ran the kernel (or it was a no-op), 0 to
    fall back to the CPU loop (only possible before dispatch)."""
    ent = kernel_entity(prog, kernel)
    reads, writes = kernel_field_access(kernel, ent)
    read_names = {f.name for f in reads}
    sg = scatter_gather_info(prog, kernel)
    halo = 0 if sg else kernel_halo(kernel)
    signature = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in kernel.params)
    vary = ", ".join(f'"o_{f.name}"' for f in writes)
    out: list[str] = []
    out.append("#ifdef STRIDE_GPU_COMPUTE")
    out.append(f"static const char STRIDE_GPU_SRC_{kernel.name}[] = {json.dumps(gen_glsl_kernel(kernel, prog, sg))};")
    out.append(f"static int gpu_exec_{kernel.name}({signature}) {{")
    out.append("    static GLuint prog = 0;")
    for f in writes:
        out.append(f"    static GLuint obuf_{f.name} = 0;")
    out.append("    static size_t ocap = 0;  /* output buffer capacity, elements */")
    out.append(f"    size_t count = g_{ent.name}_count;")
    out.append("    if (count == 0) return 1;")
    out.append("    if (count > 0x7fffffffu) return 0;")
    if sg is not None:
        _pfx = ent.name + "_"
        out.append(f"    gen_validate_{kernel.name}();  /* bijection proof before inverting */")
        out.append(f"    static StrideGpuTex inv_tex;")
        out.append(f"    static uint32_t *inv_buf = 0;")
        out.append(f"    static size_t inv_cap = 0, inv_n = 0;")
        out.append(f"    static uint64_t inv_gen = 0;")
        out.append(f"    if (inv_gen != g_stride_gen_{ent.name}_{sg} || inv_n != count) {{")
        out.append(f"        if (count > inv_cap) {{ uint32_t *nb = (uint32_t *)realloc(inv_buf, count * sizeof(uint32_t)); if (!nb) return 0; inv_buf = nb; inv_cap = count; }}")
        out.append(f"        for (size_t i = 0; i < count; i++) inv_buf[(size_t)FLD_G_{_pfx}{sg}(i)] = (uint32_t)i;")
        out.append(f"        if (!stride_gpu_tex_upload(&inv_tex, count, {GLSL_IFMT['u32']}, {GLSL_FMT['u32']}, {GLSL_GTYPE['u32']}, inv_buf)) return 0;")
        out.append(f"        inv_gen = g_stride_gen_{ent.name}_{sg}; inv_n = count;")
        out.append(f"    }}")
    out.append("    if (prog == (GLuint)-1) return 0;  /* compile failed before: stay on CPU */")
    out.append("    if (!prog) {")
    out.append(f"        static const char *vary[] = {{{vary}}};")
    out.append(f"        prog = stride_gpu_compile_tf(STRIDE_GPU_SRC_{kernel.name}, vary, {len(writes)});")
    out.append("        if (!prog) { prog = (GLuint)-1; return 0; }")
    out.append("    }")
    tex_fields = [f for f in ent.fields if f.name in read_names or f.name in {w.name for w in writes}]
    for f in tex_fields:
        out.append(f"    if (!gpu_ensure_tex_{ent.name}_{f.name}()) return 0;")
    out.append("    int W = stride_gpu_tex_w(count);")
    out.append("    size_t WH = (size_t)W * ((count + (size_t)W - 1) / (size_t)W);")
    out.append("    if (WH > ocap) {")
    for f in writes:
        ct = C_TYPES[f.type]
        out.append(f"        if (obuf_{f.name}) glDeleteBuffers(1, &obuf_{f.name});")
        out.append(f"        obuf_{f.name} = stride_gpu_make_buffer(WH * sizeof({ct}));")
        out.append(f"        if (!obuf_{f.name}) return 0;")
    out.append("        ocap = WH;")
    out.append("    }")
    out.append("    glUseProgram(prog);")
    if sg is not None:
        _unit = len(tex_fields)
        out.append(f"    glActiveTexture(GL_TEXTURE0 + {_unit});")
        out.append(f"    glBindTexture(GL_TEXTURE_2D, inv_tex.tex);")
        out.append(f'    glUniform1i(stride_gpu_uniform(prog, "u_inv"), {_unit});')
    for unit, f in enumerate(tex_fields):
        out.append(f"    glActiveTexture(GL_TEXTURE0 + {unit});")
        out.append(f"    glBindTexture(GL_TEXTURE_2D, gpu_tex_{ent.name}_{f.name}.tex);")
        out.append(f"    glUniform1i(stride_gpu_uniform(prog, \"u_{f.name}\"), {unit});")
    for idx, f in enumerate(writes):
        out.append(f"    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, {idx}, obuf_{f.name});")
    for p in kernel.params:
        out.append(f"    {GLSL_UNIFORM_FN[p.type]}(stride_gpu_uniform(prog, \"{p.name}\"), {p.name});")
    out.append("    glUniform1i(stride_gpu_uniform(prog, \"u_W\"), W);")
    out.append(f"    glUniform1i(stride_gpu_uniform(prog, \"u_lo\"), {halo});")
    if halo:
        out.append(f"    size_t hi = count > {2 * halo} ? count - {halo} : {halo};")
    else:
        out.append("    size_t hi = count;")
    out.append("    glUniform1i(stride_gpu_uniform(prog, \"u_hi\"), (int)hi);")
    out.append("    if (!stride_gpu_exec_tf(WH)) return 0;")
    for f in writes:
        out.append(f"    if (!stride_gpu_tex_store(&gpu_tex_{ent.name}_{f.name}, obuf_{f.name}, {GLSL_FMT[f.type]}, {GLSL_GTYPE[f.type]})) {{ fprintf(stderr, \"[stride-gpu] texture store failed in kernel_{kernel.name}\\n\"); exit(1); }}")
        out.append(f"    gpu_tvalid_{ent.name}_{f.name} = 1;")
        out.append(f"    gpu_cdirty_{ent.name}_{f.name} = 1;")
    out.append("    return 1;")
    out.append("}")
    out.append("#endif")
    return "\n".join(out)


def voxel_option_int(op: BuilderOp, key: str, default: int) -> int:
    return int(op.options.get(key, str(default)))


def voxel_option_block(world: VoxelWorld, op: BuilderOp, key: str, default_name: str) -> int:
    raw = op.options.get(key, default_name)
    if raw.isdigit():
        return int(raw)
    if raw in world.blocks:
        return world.blocks[raw]
    if raw in CANONICAL_BLOCK_IDS:
        return CANONICAL_BLOCK_IDS[raw]
    raise StrideError(f"{op.kind} builder: unknown block {raw!r} for option {key}")


def gen_voxel_builder_call(op: BuilderOp, world: VoxelWorld) -> str:
    if op.kind == "house":
        return (
            f"build_house_at({op.x}, {op.z}, "
            f"{voxel_option_int(op, 'width', 12)}, {voxel_option_int(op, 'depth', 10)}, "
            f"{voxel_option_int(op, 'wall_height', 5)}, "
            f"{voxel_option_block(world, op, 'material', 'planks')}, "
            f"{voxel_option_block(world, op, 'roof', 'brick')}, "
            f"{voxel_option_block(world, op, 'windows', 'glass')});"
        )
    if op.kind == "tower":
        return (
            f"build_tower_at({op.x}, {op.z}, "
            f"{voxel_option_int(op, 'height', 16)}, {voxel_option_int(op, 'radius', 3)}, "
            f"{voxel_option_block(world, op, 'material', 'stone')}, "
            f"{voxel_option_block(world, op, 'lamp', 'lamp')});"
        )
    if op.kind == "bridge":
        return (
            f"build_bridge({op.x}, {op.z}, {op.x2}, {op.z2}, "
            f"{voxel_option_int(op, 'width', 3)}, "
            f"{voxel_option_block(world, op, 'material', 'planks')});"
        )
    raise StrideError(f"unknown builder kind {op.kind!r}")


def gen_voxel_c(prog: Program, streaming: bool = False, gpu: bool = False, gpu_window: bool = False, async_streaming: bool = False, vulkan: bool = False) -> str:
    w = prog.world
    assert w is not None
    lines: list[str] = []
    lines.append("/* Generated by Stride v0.2 (Minecraft-style voxel world) -- do not edit. */")
    lines.append(f"#define STRIDE_WORLD_CHUNKS_X {w.chunks_x}")
    lines.append(f"#define STRIDE_WORLD_CHUNKS_Z {w.chunks_z}")
    lines.append(f"#define STRIDE_CHUNK_SIZE {w.chunk_size}")
    lines.append(f"#define STRIDE_WORLD_HEIGHT {w.height}")
    max_block_id = max(w.blocks.values(), default=0)
    if max_block_id <= 255:
        lines.append("/* block ids fit in one byte -> single-word packed quads "
                     "(stride_voxel.h selects the encoding from this) */")
        lines.append("#define STRIDE_QUAD_SMALL 1")
    lines.append("/* adaptive meshing: greedy rectangles for bulk meshing, "
                 "bit-row unit faces for latency-bound remeshes */")
    lines.append("#define STRIDE_GREEDY_MESH 1")
    has_stream_op = any(isinstance(op, BuilderOp) and op.kind in ("stream", "save", "load") for op in prog.voxel_ops)
    if streaming or has_stream_op or async_streaming:
        lines.append("/* streaming window (v1.5): sliding section window over an unbounded world */")
        lines.append("#define STRIDE_STREAMING 1")
    if async_streaming:
        lines.append("/* async streaming (v1.7): worker-pool section generation, frame-budget ticks */")
        lines.append("#define STRIDE_ASYNC_STREAMING 1")
    if gpu:
        lines.append("/* GPU backend (v1.6): OpenGL ES rendering of the expanded mesh */")
        lines.append("#define STRIDE_GPU_GL 1")
    if gpu_window:
        lines.append("/* GPU windowed presentation (v1.7): X11/EGL window surface */")
        lines.append("#define STRIDE_GPU_WINDOW 1")
    lines.append('#include "stride_voxel.h"')
    lines.append("")
    lines.append(f"/* World '{w.name}': {w.chunks_x * w.chunk_size} x {w.height} x {w.chunks_z * w.chunk_size} blocks */")
    lines.append("int main(int argc, char **argv) {")
    lines.append("    (void)argc; (void)argv;  /* accepts (and ignores) --count/--iters for harness compatibility */")
    lines.append("    if (!voxel_world_init()) { fprintf(stderr, \"world allocation failed\\n\"); return 1; }")
    lines.append("    voxel_counting_reset();")
    lines.append("    double terrain_ms = 0.0, initial_light_ms = 0.0, initial_mesh_ms = 0.0;")
    lines.append("    double build_edits_ms = 0.0, update_ms = 0.0, light_update_ms = 0.0, mesh_update_ms = 0.0, render_ms = 0.0;")
    lines.append("    double stream_ms = 0.0;")
    for op in prog.voxel_ops:
        if isinstance(op, BuilderOp) and op.kind == "simulate":
            rounds = voxel_option_int(op, "rounds", 100)
            per_round = voxel_option_int(op, "edits_per_round", 24)
            seed = voxel_option_int(op, "seed", 42)
            lines.append("    voxel_counting_begin();")
            lines.append("    { double e0 = g_sim_edit_ms, u0 = g_sim_update_ms, l0 = g_sim_light_ms, m0 = g_sim_mesh_ms;")
            lines.append(f"      simulate_building({rounds}, {per_round}, {seed}u);")
            lines.append("      build_edits_ms += g_sim_edit_ms - e0;")
            lines.append("      update_ms += g_sim_update_ms - u0;")
            lines.append("      light_update_ms += g_sim_light_ms - l0;")
            lines.append("      mesh_update_ms += g_sim_mesh_ms - m0; }")
            lines.append("    voxel_counting_end();")
        elif isinstance(op, BuilderOp) and op.kind == "stream":
            lines.append("    { double t = world_now_ms();")
            lines.append(f"      voxel_stream_move_to_blocking({op.x}, {op.z}); stream_ms += world_now_ms() - t; }}",)
        elif isinstance(op, BuilderOp) and op.kind == "save":
            lines.append("    { double t = world_now_ms();")
            lines.append('      if (!voxel_stream_save("stride_world.sav")) fprintf(stderr, "stride: save failed\\n"); stream_ms += world_now_ms() - t; }')
        elif isinstance(op, BuilderOp) and op.kind == "load":
            lines.append("    { double t = world_now_ms();")
            lines.append('      if (!voxel_stream_load("stride_world.sav")) fprintf(stderr, "stride: load failed\\n"); stream_ms += world_now_ms() - t; }')
        elif isinstance(op, BuilderOp):
            lines.append("    voxel_counting_begin();")
            lines.append("    { double t = world_now_ms();")
            lines.append(f"      {gen_voxel_builder_call(op, w)}")
            lines.append("      build_edits_ms += world_now_ms() - t; }")
            lines.append("    voxel_counting_end();")
        elif op == "terrain":
            lines.append("    { double t = world_now_ms(); generate_terrain(); terrain_ms += world_now_ms() - t; }")
        elif op == "sunlight":
            lines.append("    { double t = world_now_ms(); sunlight_full(); initial_light_ms += world_now_ms() - t; }")
        elif op == "mesh all":
            lines.append("    { double t = world_now_ms(); mesh_all(); initial_mesh_ms += world_now_ms() - t; }")
        elif op == "update":
            lines.append("    { double t = world_now_ms(); world_update_after_edits(); update_ms += world_now_ms() - t;")
            lines.append("      light_update_ms += g_last_light_ms; mesh_update_ms += g_last_mesh_ms; }")
        elif op == "render preview":
            lines.append("    { double t = world_now_ms();")
            lines.append('      if (!render_preview("voxel_preview.ppm")) fprintf(stderr, "warning: render failed\\n");')
            lines.append("      render_ms += world_now_ms() - t; }")
        else:
            raise StrideError(f"unknown voxel op {op!r}")
    lines.append("    voxel_counting_end();")
    lines.append("    uint64_t faces = 0, vertices = 0;")
    lines.append("    voxel_mesh_stats(&faces, &vertices);")
    lines.append("    uint64_t quads = voxel_quad_count();")
    lines.append("    uint64_t border_skips = voxel_meshes_skipped();")
    lines.append("    uint64_t gpu_update_bytes = voxel_gpu_uploaded_update_bytes();")
    lines.append("    uint64_t gpu_mesh_bytes = voxel_gpu_mesh_bytes();")
    lines.append("    uint64_t glow_checksum = voxel_glow_checksum();")
    lines.append("    double expand_t0 = world_now_ms();")
    lines.append("    uint64_t expanded_vertices = voxel_expand_mesh();")
    lines.append("    voxel_gpu_render_preview_frame();  /* no-op stub unless --gpu */")
    lines.append("    double expand_ms = world_now_ms() - expand_t0;")
    lines.append("    uint64_t edits_attempted = 0, edits_changed = 0;")
    lines.append("    voxel_edit_stats(&edits_attempted, &edits_changed);")
    lines.append("    double total_core_ms = terrain_ms + initial_light_ms + initial_mesh_ms + build_edits_ms + update_ms;")
    lines.append(
        '    printf("{\\"time_ms\\":%.3f,\\"total_core_ms\\":%.3f,\\"terrain_ms\\":%.3f,'
        '\\"initial_light_ms\\":%.3f,\\"initial_mesh_ms\\":%.3f,\\"build_edits_ms\\":%.3f,'
        '\\"update_ms\\":%.3f,\\"light_update_ms\\":%.3f,\\"mesh_update_ms\\":%.3f,'
        '\\"render_ms\\":%.3f,\\"faces\\":%llu,\\"vertices\\":%llu,\\"quads\\":%llu,\\"border_skips\\":%llu,\\"gpu_update_bytes\\":%llu,\\"gpu_mesh_bytes\\":%llu,\\"expand_ms\\":%.3f,\\"expanded_vertices\\":%llu,'
        '\\"edits_attempted\\":%llu,\\"edits_changed\\":%llu,'
        '\\"block_checksum\\":%llu,\\"light_checksum\\":%llu,\\"mesh_checksum\\":%llu,\\"glow_checksum\\":%llu,\\"stream_ms\\":%.3f,\\"gpu_backend\\":\\"%s\\",\\"gpu_lit_pixels\\":%llu,\\"gpu_render_ms\\":%.3f,\\"gpu_path\\":\\"%s\\"}\\n",'
    )
    lines.append(
        "        total_core_ms, total_core_ms, terrain_ms, initial_light_ms, initial_mesh_ms,"
    )
    lines.append(
        "        build_edits_ms, update_ms, light_update_ms, mesh_update_ms, render_ms,"
    )
    lines.append(
        "        (unsigned long long)faces, (unsigned long long)vertices, (unsigned long long)quads, (unsigned long long)border_skips, (unsigned long long)gpu_update_bytes, (unsigned long long)gpu_mesh_bytes, expand_ms, (unsigned long long)expanded_vertices,"
    )
    lines.append(
        "        (unsigned long long)edits_attempted, (unsigned long long)edits_changed,"
    )
    lines.append(
        "        (unsigned long long)voxel_block_checksum(),"
        " (unsigned long long)voxel_light_checksum(), (unsigned long long)voxel_mesh_checksum(), (unsigned long long)glow_checksum, stream_ms, voxel_gpu_backend_name(), (unsigned long long)voxel_gpu_lit_pixels(), voxel_gpu_render_ms(), voxel_gpu_path_name());"
    )
    lines.append("    return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


def gen_user_funcs_c(prog: Program) -> list[str]:
    """C definitions for user functions (prototypes first, so call
    order is free). Bodies are pure single expressions over params."""
    if not prog.funcs and not prog.ffi_funcs:
        return []
    names = {f.name for f in prog.funcs}
    ffi_names = {f.name for f in prog.ffi_funcs}
    out = ["/* user functions (v1.14): pure helpers over their params */"]
    for fn in prog.ffi_funcs:
        _sig = ", ".join(f"{c_type(p.type)} {p.name}" for p in fn.params)
        out.append(f"{c_type(fn.ret_type)} {fn.name}({_sig});  /* ffi: definition provided by host/linked C code */")
    for fn in prog.funcs:
        sig = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in fn.params)
        out.append(f"static {C_TYPES[fn.ret_type]} stride_fn_{fn.name}({sig});")
    for fn in prog.funcs:
        sig = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in fn.params)
        body = rewrite_expr(fn.body, set(), {p.name for p in fn.params}, "",
                            fn.ret_type in ("i32", "i64", "u32", "u64"), names, ffi_names, prog.enums)
        out.append(f"static {C_TYPES[fn.ret_type]} stride_fn_{fn.name}({sig}) {{ return {body}; }}")
    out.append("")
    return out


RAYCAST_C = [
    "/* raycast_dist builtin support (S7): DDA over a host grid hook.",
    "   stride_grid_solid is weak: standalone programs see empty space;",
    "   hybrid hosts (lib mode) override it with a strong definition. */",
    "__attribute__((weak)) int stride_grid_solid(int x, int y, int z) { (void)x; (void)y; (void)z; return 0; }",
    "static float stride_raycast_dist(float ox, float oy, float oz, float dx, float dy, float dz, float maxd) {",
    "    int x = (int)floorf(ox), y = (int)floorf(oy), z = (int)floorf(oz);",
    "    if (stride_grid_solid(x, y, z)) return 0.0f;",
    "    int stepx = dx > 0 ? 1 : -1, stepy = dy > 0 ? 1 : -1, stepz = dz > 0 ? 1 : -1;",
    "    float tdx = dx != 0.0f ? fabsf(1.0f / dx) : 1e30f;",
    "    float tdy = dy != 0.0f ? fabsf(1.0f / dy) : 1e30f;",
    "    float tdz = dz != 0.0f ? fabsf(1.0f / dz) : 1e30f;",
    "    float tmx = dx != 0.0f ? (stepx > 0 ? (x + 1.0f - ox) : (ox - x)) * tdx : 1e30f;",
    "    float tmy = dy != 0.0f ? (stepy > 0 ? (y + 1.0f - oy) : (oy - y)) * tdy : 1e30f;",
    "    float tmz = dz != 0.0f ? (stepz > 0 ? (z + 1.0f - oz) : (oz - z)) * tdz : 1e30f;",
    "    float t = 0.0f;",
    "    for (int guard = 0; guard < 4096; guard++) {",
    "        if (tmx <= tmy && tmx <= tmz) { x += stepx; t = tmx; tmx += tdx; }",
    "        else if (tmy <= tmz) { y += stepy; t = tmy; tmy += tdy; }",
    "        else { z += stepz; t = tmz; tmz += tdz; }",
    "        if (t > maxd) return -1.0f;",
    "        if (stride_grid_solid(x, y, z)) return t;",
    "    }",
    "    return -1.0f;",
    "}",
    "",
]


def _uses_raycast(prog: Program) -> bool:
    return any(re.search(r"\braycast_dist\s*\(", e)
               for k in prog.kernels for _t, _o, e, _x in k.statements)


def gen_validate(kernel: Kernel, prog: Program) -> str:
    """Runtime index validation for indirect kernels (v1.12).

    Gather kernels (src[idx[i]]): every index must be in [0, count).
    Scatter kernels (dst[idx[i]] = ...): every index must be in
    range AND unique -- exactly the condition under which parallel
    writes cannot race. Both checks are cheap O(n) passes run on
    every call; the parallel loop is only provably safe because
    this passes."""
    ent = kernel_entity(prog, kernel)
    prefix = ent.name + "_"
    cn = f"g_{ent.name}_count"
    # Fields written by any kernel on this entity are never cached
    # (their generation cannot be tracked soundly); all other index
    # fields validate once per generation (S8).
    written_names = {t for kk in prog.kernels
                     if kernel_entity(prog, kk).name == ent.name
                     for t, _o, _e, _x in kk.statements}
    gather_idx: list[str] = []
    for _t, _o, e, _x in kernel.statements:
        for _s, p in re.findall(r"(\w+)\s*\[\s*(\w+)\s*\[\s*i\s*\]\s*\]", e):
            if p not in gather_idx:
                gather_idx.append(p)
    scatter_idx: list[str] = []
    for _t, _o, _e, x in kernel.statements:
        if x and x not in scatter_idx:
            scatter_idx.append(x)
    out = [f"static void gen_validate_{kernel.name}(void) {{"]
    out.append("    /* Runtime-verified indices (v1.12). Scatter requires")
    out.append("       injectivity; gather requires range. The parallel loop")
    out.append("       is only provably race-free because this check passes. */")
    for x in gather_idx:
        _cache = x not in written_names
        out.append("    {")
        if _cache:
            out.append(f"        if (g_stride_vgen_{prefix}{x} == g_stride_gen_{prefix}{x}) {{}} else {{")
        out.append("        g_stride_validation_scans++;")
        out.append("        size_t nbad = 0;")
        out.append(f"        for (size_t i = 0; i < {cn}; i++) {{")
        out.append(f"            int64_t v = (int64_t)FLD_G_{prefix}{x}(i);  /* global form: no kernel-local pointer here */")
        out.append(f"            if (v < 0 || (size_t)v >= {cn}) {{")
        out.append(f"                if (nbad < 3) fprintf(stderr, \"[stride] kernel {kernel.name}: gather index field '{x}'[%zu] = %lld out of range [0,%zu)\\n\", i, (long long)v, {cn});")
        out.append("                nbad++; }")
        out.append("        }")
        out.append(f"        if (nbad) {{ fprintf(stderr, \"[stride] kernel {kernel.name}: %zu bad gather indices; aborting\\n\", nbad); exit(1); }}")
        if _cache:
            out.append(f"        g_stride_vgen_{prefix}{x} = g_stride_gen_{prefix}{x}; }}")
        out.append("    }")
    for x in scatter_idx:
        _cache = x not in written_names
        out.append("    {")
        if _cache:
            out.append(f"        if (g_stride_vgen_{prefix}{x} == g_stride_gen_{prefix}{x}) {{}} else {{")
        out.append("        g_stride_validation_scans++;")
        out.append(f"        uint8_t *seen = calloc({cn} ? {cn} : 1, 1);")
        out.append("        if (!seen) exit(1);")
        out.append("        size_t nbad = 0;")
        out.append(f"        for (size_t i = 0; i < {cn}; i++) {{")
        out.append(f"            int64_t v = (int64_t)FLD_G_{prefix}{x}(i);  /* global form: no kernel-local pointer here */")
        out.append(f"            if (v < 0 || (size_t)v >= {cn}) {{")
        out.append(f"                if (nbad < 3) fprintf(stderr, \"[stride] kernel {kernel.name}: scatter index field '{x}'[%zu] = %lld out of range [0,%zu)\\n\", i, (long long)v, {cn});")
        out.append("                nbad++; }")
        out.append("            else if (seen[v]) {")
        out.append(f"                if (nbad < 3) fprintf(stderr, \"[stride] kernel {kernel.name}: scatter index %lld duplicated (field '{x}')\\n\", (long long)v);")
        out.append("                nbad++; }")
        out.append("            else seen[v] = 1;")
        out.append("        }")
        out.append("        free(seen);")
        out.append(f"        if (nbad) {{ fprintf(stderr, \"[stride] kernel {kernel.name}: scatter index field '{x}' not injective/in-range (%zu bad); aborting\\n\", nbad); exit(1); }}")
        if _cache:
            out.append(f"        g_stride_vgen_{prefix}{x} = g_stride_gen_{prefix}{x}; }}")
        out.append("    }")
    out.append("}")
    return "\n".join(out)


def gen_save_load(ent: Entity, lib_mode: bool) -> list[str]:
    """Versioned binary serialization for one entity (magic STRDLOAD,
    version u32=1, count u64, nfields u32, then per-field columns in
    declaration order). Layout-agnostic: goes through FLD_G_ macros
    with a temp buffer. Harness names get _impl suffix (static);
    library names are public."""
    name = ent.name
    sfx = "" if lib_mode else "_impl"
    lines = []
    vis = "int" if lib_mode else "static int"
    lines.append(f"{vis} stride_{name}_save{sfx}(const char *path) {{")
    lines.append('    FILE *f = fopen(path, "wb"); if (!f) return -1;')
    lines.append("    const char magic[8] = {'S', 'T', 'R', 'D', 'L', 'O', 'A', 'D'};")
    lines.append('    if (fwrite(magic, 1, 8, f) != 8) goto fail;')
    lines.append('    uint32_t ver = 1u; if (fwrite(&ver, 4, 1, f) != 1) goto fail;')
    lines.append(f'    uint64_t n = (uint64_t)g_{name}_count; if (fwrite(&n, 8, 1, f) != 1) goto fail;')
    lines.append(f'    uint32_t nf = {len(ent.fields)}u; if (fwrite(&nf, 4, 1, f) != 1) goto fail;')
    for fld in ent.fields:
        ct = C_TYPES[fld.type]
        lines.append(f'    {{ {ct} *tmp = ({ct} *)malloc((g_{name}_count ? g_{name}_count : 1) * sizeof({ct}));')
        lines.append(f'      if (!tmp) goto fail;')
        lines.append(f'      for (size_t i = 0; i < g_{name}_count; i++) tmp[i] = FLD_G_{name}_{fld.name}(i);')
        lines.append(f'      size_t w = fwrite(tmp, sizeof({ct}), g_{name}_count, f); free(tmp);')
        lines.append(f'      if (w != g_{name}_count) goto fail; }}')
    lines.append('    if (fclose(f) != 0) return -1;')
    lines.append('    return 0;')
    lines.append('fail: fclose(f); return -1;')
    lines.append("}")
    lines.append(f"{vis} stride_{name}_load{sfx}(const char *path) {{")
    lines.append('    FILE *f = fopen(path, "rb"); if (!f) return -1;')
    lines.append('    char magic[8];')
    lines.append('    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "STRDLOAD", 8) != 0) { fclose(f); return -2; }')
    lines.append('    uint32_t ver = 0; if (fread(&ver, 4, 1, f) != 1 || ver != 1u) { fclose(f); return -3; }')
    lines.append('    uint64_t n = 0; if (fread(&n, 8, 1, f) != 1) { fclose(f); return -4; }')
    lines.append('    uint32_t nf = 0; if (fread(&nf, 4, 1, f) != 1) { fclose(f); return -5; }')
    lines.append(f'    if (nf != {len(ent.fields)}u || n > (uint64_t)g_{name}_capacity) {{ fclose(f); return -6; }}')
    for fld in ent.fields:
        ct = C_TYPES[fld.type]
        lines.append(f'    {{ {ct} *tmp = ({ct} *)malloc((n ? (size_t)n : 1) * sizeof({ct}));')
        lines.append(f'      if (!tmp) {{ fclose(f); return -7; }}')
        lines.append(f'      if (n && fread(tmp, sizeof({ct}), (size_t)n, f) != (size_t)n) {{ free(tmp); fclose(f); return -8; }}')
        lines.append(f'      for (uint64_t i = 0; i < n; i++) {{ FLD_G_{name}_{fld.name}(i) = tmp[i]; }} free(tmp); }}')
    lines.append(f'    g_{name}_count = (size_t)n;')
    lines.append('    stride_bump_all_gens();')
    lines.append('    fclose(f);')
    lines.append('    return 0;')
    lines.append("}")
    return lines


def gen_lib_api(prog: Program, ents: list[Entity]) -> list[str]:
    """Public embedding API (library mode): emitted instead of the
    harness main(). The host owns the program loop; kernels become
    callable functions and fields are reachable via accessors."""
    out: list[str] = []
    out.append("/* ---- library-mode public API (stride.py --lib) ---- */")
    out.append("int stride_create_all(void) {")
    out.append("    if (!stride_alloc_all()) return 0;")
    out.append("    stride_init_all();")
    out.append("    return 1;")
    out.append("}")
    out.append("")
    out.append("void stride_destroy(void) {")
    for ent in ents:
        prefix = ent.name + "_"
        scores = field_hotness(prog, ent)
        hot_fields = [f for f in ent.fields if scores.get(f.name, 0) > 0]
        cold_fields = [f for f in ent.fields if scores.get(f.name, 0) == 0]
        out.append("    {")
        out.append("#if STRIDE_LAYOUT == 1")
        out.append(f"        xaligned_free(g_{ent.name}_arena_base); g_{ent.name}_arena_base = 0;")
        out.append("#elif STRIDE_LAYOUT == 2")
        if hot_fields:
            out.append(f"        xaligned_free(g_{ent.name}_hot); g_{ent.name}_hot = 0;")
        for f in cold_fields:
            out.append(f"        xaligned_free(g_{prefix}{f.name}); g_{prefix}{f.name} = 0;")
        out.append("#else")
        for f in ent.fields:
            out.append(f"        xaligned_free(g_{prefix}{f.name}); g_{prefix}{f.name} = 0;")
        out.append("#endif")
        out.append("    }")
    out.append("}")
    out.append("")
    out.append("void stride_gpu_sync_all(void) {")
    out.append("#ifdef STRIDE_GPU_COMPUTE")
    out.append("    gpu_sync_all();")
    out.append("#endif")
    out.append("}")
    out.append("")
    out.append("void stride_gpu_invalidate_all(void) {")
    out.append("    /* Host wrote field data directly (e.g. via _data());")
    out.append("       force re-upload before the next GPU kernel. */")
    out.append("#ifdef STRIDE_GPU_COMPUTE")
    for ent in ents:
        for f in ent.fields:
            out.append(f"    gpu_tvalid_{ent.name}_{f.name} = 0;")
    out.append("#endif")
    out.append("}")
    out.append("")
    for ent in ents:
        prefix = ent.name + "_"
        out.append(f"size_t stride_{ent.name}_count(void) {{ return g_{ent.name}_count; }}")
        out.append(f"void stride_{ent.name}_set_count(size_t n) {{ g_{ent.name}_count = n <= g_{ent.name}_capacity ? n : g_{ent.name}_capacity; stride_bump_all_gens(); }}")
        for f in ent.fields:
            ct = C_TYPES[f.type]
            out.append(f"{ct} *stride_{ent.name}_{f.name}_data(void) {{")
            out.append("#if STRIDE_LAYOUT == 0")
            out.append(f"    return g_{prefix}{f.name};  /* SoA: contiguous column */")
            out.append("#else")
            out.append("    return 0;  /* arena/AoS: use the _at accessor */")
            out.append("#endif")
            out.append("}")
            out.append(f"{ct} stride_{ent.name}_{f.name}_at(size_t i) {{ return FLD_G_{prefix}{f.name}(i); }}")
            out.append(f"void stride_{ent.name}_{f.name}_set(size_t i, {ct} v) {{ FLD_G_{prefix}{f.name}(i) = v; g_stride_gen_{ent.name}_{f.name}++; }}")
        out.append(f"size_t stride_{ent.name}_spawn(void) {{")
        out.append(f"    if (g_{ent.name}_count >= g_{ent.name}_capacity) return (size_t)-1;")
        out.append(f"    stride_bump_all_gens();")
        out.append(f"    return g_{ent.name}_count++;")
        out.append("}")
        out.append(f"long long stride_{ent.name}_remove(size_t idx) {{")
        out.append(f"    if (idx >= g_{ent.name}_count) return -1;")
        out.append(f"    size_t last = g_{ent.name}_count - 1;")
        for f in ent.fields:
            out.append(f"    FLD_G_{prefix}{f.name}(idx) = FLD_G_{prefix}{f.name}(last);")
        out.append(f"    g_{ent.name}_count = last;")
        out.append(f"    stride_bump_all_gens();")
        out.append(f"    return (long long)last;  /* index of element moved into idx */")
        out.append("}")
        out.append("")
    for ent in ents:
        out.extend(gen_save_load(ent, lib_mode=True))
        out.append("")
    # Per-kernel CPU timers (S5): public wrappers time the impls.
    for k in prog.kernels:
        out.append(f"static double g_stride_stats_{k.name}_last_ms;")
        out.append(f"static double g_stride_stats_{k.name}_total_ms;")
        out.append(f"static long long g_stride_stats_{k.name}_calls;")
    for k in prog.kernels:
        sig = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in k.params)
        args = ", ".join(p.name for p in k.params)
        out.append(f"void kernel_{k.name}({sig}) {{")
        out.append("    double _ta = stride__now_s();")
        out.append(f"    kernel_{k.name}_impl({args});")
        out.append(f"    double _ms = (stride__now_s() - _ta) * 1e3;")
        out.append(f"    g_stride_stats_{k.name}_last_ms = _ms;")
        out.append(f"    g_stride_stats_{k.name}_total_ms += _ms;")
        out.append(f"    g_stride_stats_{k.name}_calls++;")
        out.append("}")
        out.append(f"double stride_stats_{k.name}_last_ms(void) {{ return g_stride_stats_{k.name}_last_ms; }}")
        out.append(f"double stride_stats_{k.name}_total_ms(void) {{ return g_stride_stats_{k.name}_total_ms; }}")
        out.append(f"long long stride_stats_{k.name}_calls(void) {{ return g_stride_stats_{k.name}_calls; }}")
    out.append("void stride_stats_reset(void) {")
    for k in prog.kernels:
        out.append(f"    g_stride_stats_{k.name}_last_ms = 0.0; g_stride_stats_{k.name}_total_ms = 0.0; g_stride_stats_{k.name}_calls = 0;")
    out.append("}")
    out.append("long long stride_validation_scans(void) { return (long long)g_stride_validation_scans; }")
    out.append("void stride_invalidate_validations(void) { stride_bump_all_gens(); }")
    out.append("")
    return out


def _lib_prefix_defines(prog: Program, prefix: str) -> list[str]:
    """C preprocessor renames giving every exported lib/shared symbol
    a PREFIX_ name, so several Stride libraries can link into one
    program without colliding (v1.17). Emitted identically in the
    generated C and the generated header; ffi names stay bare."""
    names = ["stride_alloc_all", "stride_init_all", "stride_create_all", "stride_destroy",
             "stride_gpu_sync_all", "stride_gpu_invalidate_all", "stride_stats_reset",
             "stride_validation_scans", "stride_invalidate_validations", "stride_grid_solid"]
    for ent in prog.entities:
        base = f"stride_{ent.name}"
        names += [f"{base}_count", f"{base}_set_count", f"{base}_spawn", f"{base}_remove",
                  f"{base}_save", f"{base}_load"]
        for f in ent.fields:
            names += [f"{base}_{f.name}_data", f"{base}_{f.name}_at", f"{base}_{f.name}_set"]
    for k in prog.kernels:
        names += [f"kernel_{k.name}", f"stride_stats_{k.name}_last_ms",
                  f"stride_stats_{k.name}_total_ms", f"stride_stats_{k.name}_calls"]
    return [f"#define {n} {prefix}_{n}" for n in names]


def gen_lib_header(prog: Program, stem: str, prefix: str = "") -> str:
    """Public header for library mode (paired with the .a archive)."""
    guard = "STRIDE_LIB_" + re.sub(r"[^A-Za-z0-9]", "_", stem).upper() + "_H"
    out = [f"#ifndef {guard}", f"#define {guard}", "",
           "#include <stddef.h>", "#include <stdint.h>", ""]
    out.append("#ifdef __cplusplus")
    out.append('extern "C" {')
    out.append("#endif")
    out.append("")
    if prefix:
        out.append(f"/* symbol namespacing: --lib-prefix {prefix} */")
        out.extend(_lib_prefix_defines(prog, prefix))
        out.append("")
    for _ename, _members in prog.enums.items():
        for _mname, _mval in _members.items():
            out.append(f"#define {_ename}_{_mname} {_mval}")
    if prog.enums:
        out.append("")
    out.append("int stride_alloc_all(void);")
    out.append("void stride_init_all(void);")
    out.append("int stride_create_all(void);")
    out.append("void stride_destroy(void);")
    out.append("void stride_gpu_sync_all(void);")
    out.append("void stride_gpu_invalidate_all(void);")
    for ent in prog.entities:
        out.append(f"size_t stride_{ent.name}_count(void);")
        out.append(f"void stride_{ent.name}_set_count(size_t n);")
        out.append(f"size_t stride_{ent.name}_spawn(void);")
        out.append(f"long long stride_{ent.name}_remove(size_t idx);")
        out.append(f"int stride_{ent.name}_save(const char *path);")
        out.append(f"int stride_{ent.name}_load(const char *path);")
        for f in ent.fields:
            ct = C_TYPES[f.type]
            out.append(f"{ct} *stride_{ent.name}_{f.name}_data(void);")
            out.append(f"{ct} stride_{ent.name}_{f.name}_at(size_t i);")
            out.append(f"void stride_{ent.name}_{f.name}_set(size_t i, {ct} v);")
    out.append("void stride_stats_reset(void);")
    out.append("long long stride_validation_scans(void);")
    out.append("void stride_invalidate_validations(void);  /* after direct _data() writes */")
    for k in prog.kernels:
        sig = ", ".join(f"{C_TYPES[p.type]} {p.name}" for p in k.params)
        out.append(f"void kernel_{k.name}({sig});")
        out.append(f"double stride_stats_{k.name}_last_ms(void);")
        out.append(f"double stride_stats_{k.name}_total_ms(void);")
        out.append(f"long long stride_stats_{k.name}_calls(void);")
    for fn in prog.ffi_funcs:
        _sig = ", ".join(f"{c_type(p.type)} {p.name}" for p in fn.params)
        out.append(f"{c_type(fn.ret_type)} {fn.name}({_sig});  /* ffi: host must define */")
    out.append("")
    out.append("#ifdef __cplusplus")
    out.append("}")
    out.append("#endif")
    out.append("")
    out.append(f"#endif  /* {guard} */")
    return "\n".join(out) + "\n"


def gen_c(prog: Program, streaming: bool = False, gpu: bool = False, gpu_window: bool = False, async_streaming: bool = False, lib_mode: bool = False, vulkan: bool = False, lib_prefix: str = "") -> str:
    if prog.world is not None:
        return gen_voxel_c(prog, streaming=streaming, gpu=gpu, gpu_window=gpu_window, async_streaming=async_streaming, vulkan=vulkan)
    ents = prog.entities
    first = ents[0]
    lines: list[str] = []
    lines.append("/* Generated by Stride -- do not edit. */")
    lines.append("#define _POSIX_C_SOURCE 200809L")
    lines.append("#include <stddef.h>")
    lines.append("#include <stdint.h>")
    lines.append("#include <stdio.h>")
    lines.append("#include <stdlib.h>")
    lines.append("#include <string.h>")
    lines.append("#include <time.h>")
    lines.append("#include <math.h>")
    lines.append("#ifdef STRIDE_GPU_COMPUTE")
    lines.append("#if defined(STRIDE_GPU_VULKAN)")
    lines.append("#include \"stride_vulkan.h\"")
    lines.append("#else")
    lines.append("#include \"stride_gpu_compute.h\"")
    lines.append("#endif")
    lines.append("#endif")
    lines.append("")
    if lib_mode and lib_prefix:
        lines.append(f"/* symbol namespacing: --lib-prefix {lib_prefix} (mirror of the generated header) */")
        lines.extend(_lib_prefix_defines(prog, lib_prefix))
        lines.append("")
    lines.append("#ifndef STRIDE_LAYOUT")
    lines.append("#define STRIDE_LAYOUT 0  /* 0=SoA separate arrays, 1=SoA single arena, 2=hot fields interleaved AoS */")
    lines.append("#endif")
    lines.append("#ifndef STRIDE_TILE")
    lines.append("#define STRIDE_TILE 0  /* cache-blocking tile size in elements; 0 = untiled */")
    lines.append("#endif")
    lines.append("#ifdef STRIDE_THREADS")
    lines.append("#include <omp.h>")
    lines.append("#endif")
    lines.append("")

    # ---- per-entity globals, hot structs, access macros ----
    hot_by_ent: dict[str, list[Field]] = {}
    for ent in ents:
        prefix = ent.name + "_"
        scores = field_hotness(prog, ent)
        hot_fields = [f for f in ent.fields if scores.get(f.name, 0) > 0]
        hot_by_ent[ent.name] = hot_fields
        hot_names = {f.name for f in hot_fields}
        lines.append(f"static size_t g_{ent.name}_count = {ent.count}ULL;")
        lines.append(f"static size_t g_{ent.name}_capacity = {(ent.capacity or ent.count)}ULL;")
        _idxf = set()
        for _kk in prog.kernels:
            if kernel_entity(prog, _kk).name != ent.name:
                continue
            for _t, _o, _e, _x in _kk.statements:
                for _s, _p in re.findall(r"(\w+)\s*\[\s*(\w+)\s*\[\s*i\s*\]\s*\]", _e):
                    _idxf.add(_p)
                if _x:
                    _idxf.add(_x)
        for f in ent.fields:
            lines.append(f"static uint64_t g_stride_gen_{ent.name}_{f.name} = 1;  /* validation caching (S8) */")
            if f.name in _idxf:
                lines.append(f"static uint64_t g_stride_vgen_{ent.name}_{f.name} = 0;")
        for f in ent.fields:
            lines.append(f"static {C_TYPES[f.type]} *restrict g_{prefix}{f.name};")
        if hot_fields:
            lines.append("#if STRIDE_LAYOUT == 2")
            members = "".join(f"{C_TYPES[f.type]} {f.name}; " for f in hot_fields)
            lines.append(f"typedef struct {{ {members}}} StrideHot_{ent.name};")
            lines.append(f"static StrideHot_{ent.name} *restrict g_{ent.name}_hot;")
            lines.append("#endif")
        for f in ent.fields:
            if f.name in hot_names:
                lines.append("#if STRIDE_LAYOUT == 2")
                lines.append(f"#define FLD_{prefix}{f.name}(i) (g_{ent.name}_hot[i].{f.name})")
                lines.append(f"#define FLD_G_{prefix}{f.name}(i) (g_{ent.name}_hot[i].{f.name})")
                lines.append("#else")
                lines.append(f"#define FLD_{prefix}{f.name}(i) ({f.name}[i])")
                lines.append(f"#define FLD_G_{prefix}{f.name}(i) (g_{prefix}{f.name}[i])")
                lines.append("#endif")
            else:
                lines.append(f"#define FLD_{prefix}{f.name}(i) ({f.name}[i])")
                lines.append(f"#define FLD_G_{prefix}{f.name}(i) (g_{prefix}{f.name}[i])")
        lines.append("")

    lines.append(
        "static uint32_t rnd_u32(uint32_t x) {\n"
        "    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15;\n"
        "    x *= 0x846ca68bu; x ^= x >> 16; return x;\n"
        "}\n"
    )
    lines.append(
        "#if defined(_WIN32)\n"
        "#include <malloc.h>\n"
        "/* MSVCRT (what MSYS2/MinGW64 links) exports no timespec_get,\n"
        " * and MinGW headers hide the declaration under -std=c11;\n"
        " * stride__now_s uses GetSystemTimeAsFileTime instead. */\n"
        "#ifndef WIN32_LEAN_AND_MEAN\n"
        "#define WIN32_LEAN_AND_MEAN\n"
        "#endif\n"
        "#ifndef NOMINMAX\n"
        "#define NOMINMAX\n"
        "#endif\n"
        "#include <windows.h>\n"
        "#else\n"
        "/* aligned_alloc is C11; MSYS2/Cygwin headers hide the declaration\n"
        " * under -std=c11, and GCC>=14 makes implicit declarations errors.\n"
        " * An identical redeclaration is legal where already declared. */\n"
        "void *aligned_alloc(size_t alignment, size_t size);\n"
        "#endif\n"
        "static void *xaligned_alloc(size_t alignment, size_t bytes) {\n"
        "    size_t rounded = (bytes + alignment - 1) & ~(alignment - 1);\n"
        "#if defined(_WIN32)  /* MinGW/MSVC may not declare aligned_alloc */\n"
        "    return _aligned_malloc(rounded, alignment);\n"
        "#else\n"
        "    return aligned_alloc(alignment, rounded);\n"
        "#endif\n"
        "}\n"
        "static __attribute__((unused)) void xaligned_free(void *p) {\n"
        "#if defined(_WIN32)\n"
        "    _aligned_free(p);\n"
        "#else\n"
        "    free(p);\n"
        "#endif\n"
        "}\n"
        "static __attribute__((unused)) double stride__now_s(void) {\n"
        "#if defined(_WIN32)  /* FILETIME: UTC, 100ns units since 1601 */\n"
        "    FILETIME ft;\n"
        "    GetSystemTimeAsFileTime(&ft);\n"
        "    {\n"
        "        unsigned long long v = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;\n"
        "        return (double)(v - 116444736000000000ULL) / 1e7;\n"
        "    }\n"
        "#else\n"
        "    struct timespec ts;\n"
        "    clock_gettime(CLOCK_MONOTONIC, &ts);\n"
        "    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;\n"
        "#endif\n"
        "}\n"
    )

    # ---- alloc_all (per entity, variant layout) ----
    for ent in ents:
        lines.append(f"static unsigned char *g_{ent.name}_arena_base __attribute__((unused));")
    lines.append(("int stride_alloc_all(void) {" if lib_mode else "static int alloc_all(void) {"))
    for ent in ents:
        prefix = ent.name + "_"
        cn = f"g_{ent.name}_capacity"
        scores = field_hotness(prog, ent)
        hot_fields = hot_by_ent[ent.name]
        cold_fields = [f for f in ent.fields if scores.get(f.name, 0) == 0]
        lines.append("    {")
        lines.append("#if STRIDE_LAYOUT == 1")
        arena_order = sorted(ent.fields, key=lambda f: (-scores.get(f.name, 0), ent.fields.index(f)))
        lines.append("    size_t total = 0, off;")
        for f in arena_order:
            lines.append(f"    off = (total + 63) & ~(size_t)63; total = off + {cn} * sizeof({C_TYPES[f.type]});")
        lines.append("    unsigned char *arena = xaligned_alloc(64, total);")
        lines.append(f"    g_{ent.name}_arena_base = arena;")
        lines.append("    if (!arena) return 0;")
        lines.append("    off = 0;")
        for f in arena_order:
            lines.append(f"    g_{prefix}{f.name} = ({C_TYPES[f.type]} *)(arena + ((off + 63) & ~(size_t)63)); off = ((off + 63) & ~(size_t)63) + {cn} * sizeof({C_TYPES[f.type]});")
        lines.append("#elif STRIDE_LAYOUT == 2")
        if hot_fields:
            lines.append(f"    g_{ent.name}_hot = xaligned_alloc(64, {cn} * sizeof(StrideHot_{ent.name}));")
            lines.append(f"    if (!g_{ent.name}_hot) return 0;")
        for f in cold_fields:
            lines.append(f"    g_{prefix}{f.name} = xaligned_alloc(64, {cn} * sizeof({C_TYPES[f.type]}));")
            lines.append(f"    if (!g_{prefix}{f.name}) return 0;")
        lines.append("#else")
        for f in ent.fields:
            lines.append(f"    g_{prefix}{f.name} = xaligned_alloc(64, {cn} * sizeof({C_TYPES[f.type]}));")
            lines.append(f"    if (!g_{prefix}{f.name}) return 0;")
        lines.append("#endif")
        lines.append("    }")
    lines.append("    return 1;")
    lines.append("}")
    lines.append("")

    # Index-only fields (used solely as gather/scatter indices and
    # never written by any kernel) init to the identity permutation,
    # so validation passes by construction in generated examples.
    index_only: dict[str, set[str]] = {}
    for ent in ents:
        targets_e: set[str] = set()
        reads_e: set[str] = set()
        for k in prog.kernels:
            if kernel_entity(prog, k) is not ent:
                continue
            for t, _o, e, x in k.statements:
                targets_e.add(t)
                if x:
                    reads_e.add(x)
                for _src_f, p in re.findall(r"(\w+)\s*\[\s*(\w+)\s*\[\s*i\s*\]\s*\]", e):
                    reads_e.add(p)
        index_only[ent.name] = {f.name for f in ent.fields
                                if f.name in reads_e and f.type in ("i32", "u32") and f.name not in targets_e}
    lines.append("static uint64_t g_stride_validation_scans __attribute__((unused));")
    lines.append("static void stride_bump_all_gens(void) {")
    for ent in ents:
        for f in ent.fields:
            lines.append(f"    g_stride_gen_{ent.name}_{f.name}++;")
    lines.append("}")
    lines.append("")
    # ---- init_all (per entity, same deterministic rule) ----
    lines.append(("void stride_init_all(void) {" if lib_mode else "static void init_all(void) {"))
    for ent in ents:
        prefix = ent.name + "_"
        cn = f"g_{ent.name}_count"
        hot_names = {f.name for f in hot_by_ent[ent.name]}
        for idx, f in enumerate(ent.fields):
            salt = (idx + 1) * 0x9E3779B1
            lines.append(f"    for (size_t i = 0; i < {cn}; i++) {{")
            if f.name not in index_only[ent.name]:
                lines.append(f"        uint32_t h = rnd_u32((uint32_t)i * 2654435761u ^ {salt}u);")
            if f.name in index_only[ent.name]:
                rhs = f"({C_TYPES[f.type]})i"  # identity permutation
            elif f.type in ("f16", "f32", "f64"):
                rhs = f"({C_TYPES[f.type]})(((h >> 8) * (1.0 / 16777216.0)) * 2.0 - 1.0)"
            elif f.type.startswith("u"):
                rhs = f"({C_TYPES[f.type]})h"
            else:
                rhs = f"({C_TYPES[f.type]})((int32_t)(h % 1000u))"
            if f.name in hot_names:
                lines.append("#if STRIDE_LAYOUT == 2")
                lines.append(f"        g_{ent.name}_hot[i].{f.name} = {rhs};")
                lines.append("#else")
                lines.append(f"        g_{prefix}{f.name}[i] = {rhs};")
                lines.append("#endif")
            else:
                lines.append(f"        g_{prefix}{f.name}[i] = {rhs};")
            lines.append("    }")
    lines.append("    stride_bump_all_gens();")
    lines.append("}")
    lines.append("")

    lines.append(gen_gpu_state_vulkan(prog) if vulkan else gen_gpu_state(prog))
    lines.append("")
    for kernel in prog.kernels:
        if kernel_needs_validate(kernel):
            lines.append(gen_validate(kernel, prog))
            lines.append("")
    lines.extend(gen_user_funcs_c(prog))
    if _uses_raycast(prog):
        lines.extend(RAYCAST_C)
    for kernel in prog.kernels:
        if gpu_eligible(prog, kernel):
            lines.append(gen_gpu_exec_vulkan(kernel, prog) if vulkan else gen_gpu_exec(kernel, prog))
            lines.append("")
        _sync = gen_gpu_cpu_sync(kernel, prog)
        if _sync:
            lines.append(_sync)
            lines.append("")
    for kernel in prog.kernels:
        lines.append(gen_kernel(kernel, prog, lib_mode))
        lines.append("")

    def kernel_call(k: Kernel) -> str:
        args = ", ".join(default_scalar(p.name, p.type) for p in k.params)
        return f"kernel_{k.name}({args})"

    if not lib_mode:
        for ent in ents:
            lines.extend(gen_save_load(ent, lib_mode=False))
            lines.append("")
    if lib_mode:
        lines.extend(gen_lib_api(prog, ents))
        return "\n".join(lines) + "\n"
    lines.append("int main(int argc, char **argv) {")
    lines.append("    long iters = 100;")
    lines.append("    const char *save_path = NULL;")
    lines.append("    const char *load_path = NULL;")
    lines.append("    for (int a = 1; a < argc; a++) {")
    count_assigns = " ".join(f"g_{ent.name}_count = v <= g_{ent.name}_capacity ? v : g_{ent.name}_capacity;" for ent in ents)
    lines.append(f'        if (strcmp(argv[a], "--count") == 0 && a + 1 < argc) {{ size_t v = (size_t)atoll(argv[++a]); {count_assigns} }}')
    lines.append('        else if (strcmp(argv[a], "--iters") == 0 && a + 1 < argc) iters = atol(argv[++a]);')
    lines.append('        else if (strcmp(argv[a], "--save") == 0 && a + 1 < argc) save_path = argv[++a];')
    lines.append('        else if (strcmp(argv[a], "--load") == 0 && a + 1 < argc) load_path = argv[++a];')
    lines.append("    }")
    lines.append("    if (!alloc_all()) { fprintf(stderr, \"allocation failed\\n\"); return 1; }")
    lines.append("    init_all();")
    lines.append("    if (load_path) {")
    for ent in ents:
        lines.append(f'        {{ char pbuf_{ent.name}[1024]; snprintf(pbuf_{ent.name}, sizeof(pbuf_{ent.name}), "%s.{ent.name}", load_path);')
        lines.append(f'          int rc = stride_{ent.name}_load_impl(pbuf_{ent.name});')
        lines.append('          if (rc != 0) { fprintf(stderr, "load %s failed (%d)\\n", pbuf_' + ent.name + ', rc); return 1; } }')
    lines.append("    }")
    lines.append("#ifdef STRIDE_THREADS")
    lines.append("    omp_set_num_threads(STRIDE_THREADS);")
    lines.append("#endif")
    for k in prog.kernels:
        lines.append(f"    {kernel_call(k)};  /* warmup */")
    lines.append("    double _t0 = stride__now_s();")
    lines.append("    for (long it = 0; it < iters; it++) {")
    for k in prog.kernels:
        lines.append(f"        {kernel_call(k)};")
    lines.append("    }")
    lines.append("    double ms = (stride__now_s() - _t0) * 1e3;")
    lines.append("#ifdef STRIDE_GPU_COMPUTE")
    lines.append("    gpu_sync_all();  /* resident textures are the truth; refresh CPU arrays */")
    lines.append("#endif")
    lines.append("    if (save_path) {")
    for ent in ents:
        lines.append(f'        {{ char pbuf_{ent.name}[1024]; snprintf(pbuf_{ent.name}, sizeof(pbuf_{ent.name}), "%s.{ent.name}", save_path);')
        lines.append(f'          int rc = stride_{ent.name}_save_impl(pbuf_{ent.name});')
        lines.append('          if (rc != 0) { fprintf(stderr, "save %s failed (%d)\\n", pbuf_' + ent.name + ', rc); return 1; } }')
    lines.append("    }")
    lines.append("    double checksum = 0.0;")
    for ent in ents:
        prefix = ent.name + "_"
        lines.append(f"    for (size_t i = 0; i < g_{ent.name}_count; i++) {{")
        terms = " + ".join(f"(double)FLD_G_{prefix}{f.name}(i)" for f in ent.fields)
        lines.append(f"        checksum += {terms};")
        lines.append("    }")
    lines.append(
        '    printf("{\\"time_ms\\":%.3f,\\"checksum\\":%.9g,\\"count\\":%zu,\\"iters\\":%ld}\\n",'
        f" ms, checksum, g_{first.name}_count, iters);"
    )
    lines.append("    return 0;")
    lines.append("}")
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------
# Compilation + autotuning
# --------------------------------------------------------------------------

LAYOUT_NUM = {"soa": 0, "arena": 1, "aos": 2}


@dataclass
class Variant:
    parallel: bool = True
    simd: bool = True
    unroll: int = 8
    sec_greedy: int | None = None  # voxel programs: STRIDE_SEC_GREEDY_MAX_PALETTE
    layout: str = "soa"            # soa | arena | aos (entity programs)
    march: str = "native"          # native | x86-64-v3 | x86-64-v2
    threads: int = 0               # 0 = OpenMP default (entity programs)
    tile: int = 0                  # cache-blocking tile (elements); 0 = untiled
    gpu_compute: bool = False      # GPU offload of entity kernels (ES transform feedback)
    vulkan: bool = False             # Vulkan compute backend (implies gpu_compute; SPIR-V via glslang)
    ffi_libs: list[str] = dc_field(default_factory=list)  # --ffi-lib specs, passed verbatim to the linker
    fast_math: bool = False        # -ffast-math (opt-in; may break bit-exactness)
    debug: bool = False            # -O0 -g, no LTO (gdb-friendly generated code)
    werror: bool = False           # -Werror (warnings-clean gate)
    llvm: bool = False             # clang emit-llvm -> opt -O3 -> llc (serial; no libomp needed)
    bolt: bool = False             # llvm-bolt post-link layout (instrument/train/optimize)

    def label(self) -> str:
        base = f"p{int(self.parallel)}_s{int(self.simd)}_u{self.unroll}"
        if self.layout != "soa":
            base += f"_L{self.layout}"
        if self.march != "native":
            base += f"_m{self.march}"
        if self.threads:
            base += f"_t{self.threads}"
        if self.tile:
            base += f"_T{self.tile}"
        if self.gpu_compute:
            base += "_gpu"
        if self.vulkan:
            base += "_vk"
        if self.fast_math:
            base += "_fm"
        if self.llvm:
            base += "_llvm"
        if self.bolt:
            base += "_bolt"
        return base if self.sec_greedy is None else f"{base}_g{self.sec_greedy}"

    def defines(self) -> list[str]:
        defs = []
        if self.parallel:
            defs.append("-DSTRIDE_PARALLEL=1")
        if self.simd:
            defs.append("-DSTRIDE_SIMD=1")
        if self.sec_greedy is not None:
            defs.append(f"-DSTRIDE_SEC_GREEDY_MAX_PALETTE={self.sec_greedy}")
        if self.layout != "soa":
            defs.append(f"-DSTRIDE_LAYOUT={LAYOUT_NUM[self.layout]}")
        if self.threads:
            defs.append(f"-DSTRIDE_THREADS={self.threads}")
        if self.tile:
            defs.append(f"-DSTRIDE_TILE={self.tile}")
        if self.gpu_compute:
            defs.append("-DSTRIDE_GPU_COMPUTE=1")
        if self.vulkan:
            defs.append("-DSTRIDE_GPU_VULKAN=1")
        return defs

    def compiler_flags(self) -> list[str]:
        # GCC on Apple Silicon rejects -march=native (native resolves to a
        # -mcpu value such as apple-m1); use -mcpu=native there instead.
        if (sys.platform == "darwin" and self.march == "native"
                and platform.machine().lower().startswith(("arm", "aarch"))):
            arch_flag = "-mcpu=native"
        else:
            arch_flag = f"-march={self.march}"
        if self.debug:
            flags = ["-g", arch_flag]
            if self.werror:
                flags.append("-Werror")
            return flags
        flags = [arch_flag, "-mtune=native"]
        if self.fast_math:
            flags.append("-ffast-math")
        if self.werror:
            flags.append("-Werror")
        if self.unroll:
            flags += [
                "-funroll-loops",
                f"--param=max-unroll-times={self.unroll}",
                "--param=max-unrolled-insns=800",
            ]
        return flags


def variant_priority(v: Variant) -> tuple:
    # Likely winners first, so a tight compile budget still finds a good build.
    score = 0
    if v.parallel:
        score -= 4
    if v.simd:
        score -= 4
    if v.unroll == 8:
        score -= 2
    elif v.unroll == 16:
        score -= 1
    return (score, v.label())


def _gpu_libs() -> list[str]:
    if sys.platform == "win32":
        return ["-lEGL", "-lGLESv2"]  # MinGW/Mesa import libs (no soname syntax)
    return ["-l:libEGL.so.1", "-l:libGLESv2.so.2"]


def _vulkan_libs() -> list[str]:
    if sys.platform == "win32":
        return ["-lvulkan-1"]  # MinGW/LunarG import lib name
    return ["-l:libvulkan.so.1"]  # soname: no -lvulkan symlink without -dev pkg


def _llvm_object(c_path: Path, obj_path: Path, variant: Variant, runtime_dir: Path) -> None:
    """LLVM backend (S8): clang -emit-llvm -> opt -O3 (loop/SLP
    vectorization over the checker-proven generated C) -> llc
    object. Clang runs without -fopenmp (the tarball/distro libomp
    runtime is not assumed), so OpenMP pragmas drop to serial
    execution while vectorization still applies; the object links
    with the regular cc driver. Checker proofs (restrict
    pointers, no-alias field access, proven index validity) are
    already encoded in the generated C and carried into the IR."""
    clang = os.environ.get("CLANG") or shutil.which("clang")
    if not clang:
        raise StrideError("--llvm needs clang: install clang or set CLANG=/path/to/clang")
    bindir = Path(clang).resolve().parent
    opt = bindir / "opt"
    llc = bindir / "llc"
    for tool in (opt, llc):
        if not tool.exists():
            raise StrideError(f"--llvm: expected {tool} next to clang ({clang})")
    # Drop defines that require omp.h (clang is invoked without -fopenmp).
    defs = [d for d in variant.defines()
            if not d.startswith(("-DSTRIDE_PARALLEL", "-DSTRIDE_SIMD", "-DSTRIDE_THREADS"))]
    ll_path = obj_path.with_suffix(".ll")
    opt_path = obj_path.with_suffix(".opt.ll")
    steps = [
        [clang, "-O1", "-S", "-emit-llvm", "-std=c11",
         "-I", str(runtime_dir), *defs, f"-march={variant.march}",
         *(["-ffast-math"] if variant.fast_math else []),
         str(c_path), "-o", str(ll_path)],
        [str(opt), "-O3", "-S", str(ll_path), "-o", str(opt_path)],
        [str(llc), "-O3", f"-mcpu={variant.march}", "-relocation-model=pic",
         "-filetype=obj", str(opt_path), "-o", str(obj_path)],
    ]
    for cmd in steps:
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise StrideError(f"LLVM backend step failed:\n$ {' '.join(cmd)}\n{r.stderr.strip()}")
    ll_path.unlink(missing_ok=True)
    opt_path.unlink(missing_ok=True)


def _bolt_pass(out_path: Path) -> None:
    """BOLT-style post-link layout (S8): instrument the binary,
    run it once (training), then rewrite hot code layout from the
    collected profile. The input binary must have been linked
    with -Wl,--emit-relocs (compile_c handles that when bolt is on)."""
    bolt = os.environ.get("LLVM_BOLT") or shutil.which("llvm-bolt")
    if not bolt:
        raise StrideError("--bolt needs llvm-bolt: install llvm-bolt or set LLVM_BOLT=/path/to/llvm-bolt")
    work = out_path.parent
    inst = work / (out_path.stem + ".bolt_inst")
    prof = work / (out_path.stem + ".bolt_prof.fdata")
    tmp_out = work / (out_path.stem + ".bolt_out")
    steps = [
        [bolt, str(out_path), "-o", str(inst), "--instrument",
         f"--instrumentation-file={prof}"],
        [str(inst)],
        [bolt, str(out_path), "-o", str(tmp_out), f"--data={prof}"],
    ]
    for cmd in steps:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
        if r.returncode != 0:
            raise StrideError(f"BOLT step failed:\n$ {' '.join(cmd)}\n{r.stderr.strip()[-1200:]}")
    shutil.move(str(tmp_out), str(out_path))
    inst.unlink(missing_ok=True)
    prof.unlink(missing_ok=True)
    print("[stride] BOLT layout applied")


def compile_c(c_path: Path, out_path: Path, variant: Variant, cc: str, extra_libs: list[str] | None = None, extra_flags: list[str] | None = None, lto: bool = True) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    runtime_dir = Path(__file__).resolve().parent / "runtime"
    libs = list(extra_libs or [])
    if getattr(variant, "vulkan", False):
        libs += _vulkan_libs()
    elif variant.gpu_compute:
        libs += _gpu_libs()
    libs += list(getattr(variant, "ffi_libs", []) or [])
    if variant.llvm:
        if extra_flags:
            raise StrideError("--llvm cannot combine with extra profile flags (e.g. --pgo)")
        obj_path = out_path.parent / (out_path.stem + ".llvm.o")
        _llvm_object(c_path, obj_path, variant, runtime_dir)
        cmd = [cc, "-fopenmp", str(obj_path), "-o", str(out_path), "-lm", *libs,
               *(["-Wl,--emit-relocs"] if variant.bolt else [])]
        result = subprocess.run(cmd, capture_output=True, text=True)
        obj_path.unlink(missing_ok=True)
        if result.returncode != 0:
            raise StrideError(
                f"LLVM link failed:\n$ {' '.join(cmd)}\n{result.stderr.strip()}"
            )
    else:
        cmd = [
            cc, ("-O0" if variant.debug else "-O3"), "-std=c11",
            "-Wall", "-Wextra", "-fopenmp", *(["-flto"] if lto and not variant.debug else []),
            "-I", str(runtime_dir),
            *variant.defines(),
            *variant.compiler_flags(),
            *(extra_flags or []),
            str(c_path), "-o", str(out_path), "-lm", *libs,
            *(["-Wl,--emit-relocs"] if variant.bolt else []),
        ]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            raise StrideError(
                f"backend compile failed:\n$ {' '.join(cmd)}\n{result.stderr.strip()}"
            )
    if variant.bolt:
        _bolt_pass(out_path)


def compile_lib(c_path: Path, out_path: Path, variant: Variant, cc: str, shared: bool = False) -> None:
    """Library mode: compile generated C to an object and archive it
    (.a), or --shared: link it as a shared library (.so/.dll) with
    variant.ffi_libs linked in. No LTO (host links under its own
    flags); GPU-compute EGL/GLES libs are the host's link-time
    responsibility in .a mode."""
    out_path.parent.mkdir(parents=True, exist_ok=True)
    runtime_dir = Path(__file__).resolve().parent / "runtime"
    obj_path = out_path.parent / (out_path.stem + "_libobj.o")
    if variant.llvm:
        _llvm_object(c_path, obj_path, variant, runtime_dir)
    else:
        cmd = [
            cc, ("-O0" if variant.debug else "-O3"), "-std=c11",
            "-Wall", "-Wextra", "-fopenmp",
            *(["-fPIC"] if shared else []),
            "-I", str(runtime_dir),
            *variant.defines(),
            *variant.compiler_flags(),
            "-c", str(c_path), "-o", str(obj_path),
        ]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            raise StrideError(
                f"backend compile failed:\n$ {' '.join(cmd)}\n{result.stderr.strip()}"
            )
    if shared:
        link_cmd = [cc, "-shared", "-fopenmp", str(obj_path), "-o", str(out_path), "-lm", *variant.ffi_libs]
        if variant.gpu_compute:
            link_cmd += _vulkan_libs() if variant.vulkan else _gpu_libs()
        link_result = subprocess.run(link_cmd, capture_output=True, text=True)
        if link_result.returncode != 0:
            raise StrideError(f"shared link failed:\n$ {' '.join(link_cmd)}\n{link_result.stderr.strip()}")
    else:
        ar_result = subprocess.run(["ar", "rcs", str(out_path), str(obj_path)], capture_output=True, text=True)
        if ar_result.returncode != 0:
            raise StrideError(f"archive failed: {ar_result.stderr.strip()}")
    obj_path.unlink(missing_ok=True)


def compile_c_pgo(c_path: Path, out_path: Path, variant: Variant, cc: str, extra_libs: list[str] | None = None) -> None:
    # Two-stage profile-guided build: instrumented binary (no LTO,
    # for reliable counters) runs the program once on its default
    # workload, then the shipped binary rebuilds with
    # -fprofile-use (block layout / branch / inline decisions from
    # real execution). Falls back to a hard error with the gcc
    # output if either stage fails.
    prof_dir = out_path.parent / "pgo_profile"
    shutil.rmtree(prof_dir, ignore_errors=True)
    prof_dir.mkdir(parents=True, exist_ok=True)
    instr_bin = out_path.parent / "pgo_instrumented"
    compile_c(c_path, instr_bin, variant, cc, extra_libs,
              extra_flags=[f"-fprofile-generate={prof_dir}"], lto=False)
    result = subprocess.run([str(instr_bin)], capture_output=True, text=True, timeout=600)
    if result.returncode != 0:
        raise StrideError(f"PGO training run failed: {result.stderr.strip()}")
    print(f"[stride] PGO profile collected ({prof_dir}); rebuilding optimized")
    compile_c(c_path, out_path, variant, cc, extra_libs,
              extra_flags=[f"-fprofile-use={prof_dir}", "-fprofile-correction", "-Wno-coverage-mismatch"])


def run_bench(binary: Path, count: int, iters: int) -> dict:
    result = subprocess.run(
        [str(binary), "--count", str(count), "--iters", str(iters)],
        capture_output=True, text=True, timeout=600,
    )
    if result.returncode != 0:
        raise StrideError(f"benchmark binary failed: {result.stderr.strip()}")
    last = result.stdout.strip().splitlines()[-1]
    return json.loads(last)


def autotune(
    c_path: Path,
    out_path: Path,
    cc: str,
    count: int,
    tune_iters: int,
    budget_seconds: float,
    pgo: bool = False,
) -> Variant:
    # Coordinate descent over all build dimensions (parallel, simd,
    # unroll, data layout, -march, thread count): start from the
    # shipped default, sweep one dimension at a time keeping the
    # best value, repeat until a full pass finds no improvement
    # (beyond a 2% noise guard) or the time budget runs out. This
    # scales to many dimensions where a full grid would explode,
    # and likely winners are tried first within each dimension.
    dims: list[tuple[str, list]] = [
        ("parallel", [True, False]),
        ("simd", [True, False]),
        ("unroll", [8, 16, 4, 32, 0]),
        ("layout", ["soa", "arena", "aos"]),
        ("march", ["native", "x86-64-v3", "x86-64-v2"]),
        ("threads", [0, 2, 4, 1]),
        ("tile", [0, 16384, 4096, 65536, 262144]),
        ("gpu_compute", [False, True]),
    ]
    tune_dir = out_path.parent / "tune"
    tune_dir.mkdir(parents=True, exist_ok=True)
    start = time.monotonic()
    cache: dict[str, float] = {}
    tried: list[dict] = []

    def bench_median(v: Variant, reps: int) -> float:
        tmp_bin = tune_dir / v.label()
        compile_c(c_path, tmp_bin, v, cc)
        times = sorted(
            float(run_bench(tmp_bin, count, tune_iters)["time_ms"])
            for _ in range(reps)
        )
        return times[len(times) // 2]

    def evaluate(v: Variant) -> float | None:
        lbl = v.label()
        if lbl in cache:
            return cache[lbl]
        if cache and time.monotonic() - start > budget_seconds:
            return None  # budget spent: keep current best
        ms = bench_median(v, 3)
        cache[lbl] = ms
        tried.append({"variant": lbl, "time_ms": ms})
        print(f"  {lbl:28s} {ms:9.3f} ms")
        return ms

    best = Variant()
    best_ms = evaluate(best)
    assert best_ms is not None
    print(f"[autotune] descent from {best.label()} at {best_ms:.3f} ms (budget {budget_seconds:.0f}s)...")
    improved = True
    while improved:
        improved = False
        for dim, values in dims:
            for val in values:
                if getattr(best, dim) == val:
                    continue
                cand = Variant(**{**{d: getattr(best, d) for d, _ in dims}, dim: val})
                ms = evaluate(cand)
                if ms is not None and ms < best_ms * 0.98:
                    best, best_ms = cand, ms
                    improved = True
                    print(f"[autotune] -> {best.label()} at {best_ms:.3f} ms")
                    break
    print(f"[autotune] descent winner: {best.label()} at {best_ms:.3f} ms")
    # Safeguard: fresh median-of-5 head-to-head against the shipped
    # default, so tune-scale noise can never make the result worse
    # than what we would have shipped without tuning.
    default = Variant()
    if best.label() != default.label():
        ms_best = bench_median(best, 5)
        ms_def = bench_median(default, 5)
        print(f"[autotune] verify (median-of-5): {best.label()} {ms_best:.3f} ms vs default {ms_def:.3f} ms")
        if ms_def < ms_best:
            print("[autotune] default wins verification; shipping default")
            best, best_ms = default, ms_def
        else:
            best_ms = ms_best
    print(f"[autotune] winner: {best.label()} at {best_ms:.3f} ms")
    if pgo:
        compile_c_pgo(c_path, out_path, best, cc)
    else:
        compile_c(c_path, out_path, best, cc)
    config = {
        "winner": {
            "parallel": best.parallel,
            "simd": best.simd,
            "unroll": best.unroll,
            "layout": best.layout,
            "march": best.march,
            "threads": best.threads,
        },
        "winner_time_ms": best_ms,
        "tune_count": count,
        "tune_iters": tune_iters,
        "search": "coordinate descent",
        "tried": tried,
    }
    (out_path.parent / "tuned_config.json").write_text(json.dumps(config, indent=2) + "\n")
    return best


def autotune_voxel(
    c_path: Path,
    out_path: Path,
    cc: str,
    budget_seconds: float,
    reps: int,
    extra_libs: list[str] | None = None,
    pgo: bool = False,
) -> Variant:
    # Search the per-section greedy-meshing palette threshold (the
    # STRIDE_SEC_GREEDY_MAX_PALETTE knob). Objective: median
    # total_core_ms over `reps` full runs. The shipped default (3)
    # is tried first, then likely contenders. Parallel/SIMD/unroll
    # stay at their defaults: threshold is the dimension this
    # search exists for (roadmap: autotuner-chosen thresholds).
    thresholds = [3, 0, 2, 4, 6, 1, 99]
    tune_dir = out_path.parent / "tune"
    tune_dir.mkdir(parents=True, exist_ok=True)
    start = time.monotonic()
    best: Variant | None = None
    best_ms: float | None = None
    tried: list[dict] = []

    print(f"[autotune-voxel] searching {len(thresholds)} palette thresholds (budget {budget_seconds:.0f}s, reps {reps})...")
    for t in thresholds:
        elapsed = time.monotonic() - start
        if best is not None and elapsed > budget_seconds:
            print(f"[autotune-voxel] budget reached after {elapsed:.1f}s; keeping best so far")
            break
        v = Variant(parallel=True, simd=True, unroll=8, sec_greedy=t)
        tmp_bin = tune_dir / v.label()
        compile_c(c_path, tmp_bin, v, cc, extra_libs)
        totals: list[float] = []
        init_mesh: list[float] = []
        for _ in range(reps):
            stats = run_bench(tmp_bin, 1, 1)
            totals.append(float(stats["total_core_ms"]))
            init_mesh.append(float(stats["initial_mesh_ms"]))
        totals.sort()
        init_mesh.sort()
        ms = totals[len(totals) // 2]
        im = init_mesh[len(init_mesh) // 2]
        tried.append({"variant": v.label(), "sec_greedy_max_palette": t,
                      "total_core_ms": ms, "initial_mesh_ms": im})
        print(f"  g<={t:<3} total {ms:9.3f} ms   initial_mesh {im:7.3f} ms")
        # Rank by initial_mesh: it is the only phase the threshold
        # controls (edit remeshes are always bit-row), so total_core
        # would only add cross-phase measurement noise to the choice.
        if best_ms is None or im < best_ms:
            best, best_ms = v, im

    assert best is not None
    print(f"[autotune-voxel] winner: palette<={best.sec_greedy} at {best_ms:.3f} ms median initial mesh")
    if pgo:
        compile_c_pgo(c_path, out_path, best, cc, extra_libs)
    else:
        compile_c(c_path, out_path, best, cc, extra_libs)
    config = {
        "winner": {"sec_greedy_max_palette": best.sec_greedy,
                   "parallel": best.parallel, "simd": best.simd, "unroll": best.unroll},
        "winner_initial_mesh_ms": best_ms,
        "reps": reps,
        "tried": tried,
    }
    (out_path.parent / "tuned_config.json").write_text(json.dumps(config, indent=2) + "\n")
    return best


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def main(argv: list[str]) -> int:
    if "--version" in argv:
        print(f"stride {STRIDE_VERSION}")
        return 0
    parser = argparse.ArgumentParser(prog="stride", description="Stride compiler v0.1")
    sub = parser.add_subparsers(dest="command", required=True)

    c = sub.add_parser("compile", help="compile a .stride program")
    c.add_argument("input")
    c.add_argument("-o", "--output", required=True)
    c.add_argument("--emit-c", help="also write the generated C to this path")
    c.add_argument("--cc", default=os.environ.get("CC", "gcc"))
    c.add_argument("--tune", action="store_true", help="autotune build variants")
    c.add_argument("--pgo", action="store_true", help="profile-guided build: instrumented run, then optimized rebuild")
    c.add_argument("--fast-math", action="store_true", help="add -ffast-math (opt-in: can change FP results; huge wins on select-heavy kernels)")
    c.add_argument("--debug", action="store_true", help="debug build: -O0 -g, no LTO (for gdb on generated code)")
    c.add_argument("--werror", action="store_true", help="treat backend warnings as errors")
    c.add_argument("--llvm", action="store_true", help="LLVM backend: clang -emit-llvm -> opt -O3 -> llc (serial, vectorized; needs clang)")
    c.add_argument("--bolt", action="store_true", help="BOLT post-link layout: instrument, train, optimize (needs llvm-bolt)")
    c.add_argument("--tune-count", type=int, default=1_000_000)
    c.add_argument("--tune-iters", type=int, default=20)
    c.add_argument("--tune-reps", type=int, default=5, help="repetitions per variant for --tune on voxel programs")
    c.add_argument("--sec-greedy", type=int, default=None, help="voxel programs: per-section greedy palette threshold (STRIDE_SEC_GREEDY_MAX_PALETTE)")
    c.add_argument("--streaming", action="store_true", help="voxel programs: sliding-window streaming worlds (STRIDE_STREAMING)")
    c.add_argument("--gpu", action="store_true", help="voxel programs: OpenGL ES GPU backend, headless EGL rendering (STRIDE_GPU_GL; links EGL/GLESv2)")
    c.add_argument("--gpu-window", action="store_true", help="voxel programs: --gpu plus X11 windowed presentation API (STRIDE_GPU_WINDOW; links X11)")
    c.add_argument("--async-streaming", action="store_true", help="voxel programs: worker-pool async section generation with frame budgets (STRIDE_ASYNC_STREAMING; links pthread)")
    c.add_argument(
        "--budget-seconds", type=float, default=86400.0,
        help="autotuning budget (default 86400 = 24h max)",
    )
    c.add_argument("--no-parallel", action="store_true")
    c.add_argument("--no-simd", action="store_true")
    c.add_argument("--unroll", type=int, default=8)
    c.add_argument("--layout", choices=["soa", "arena", "aos"], default="soa", help="entity programs: field layout (soa | arena | aos hot pack)")
    c.add_argument("--march", default="native", help="entity programs: -march level (native | x86-64-v3 | x86-64-v2)")
    c.add_argument("--threads", type=int, default=0, help="entity programs: OpenMP thread count (0 = default)")
    c.add_argument("--tile", type=int, default=0, help="entity programs: loop tile size in elements (0 = untiled)")
    c.add_argument("--gpu-compute", action="store_true", help="entity programs: offload kernels to the GPU (OpenGL ES transform feedback; f32/i32/u32 fields only)")
    c.add_argument("--ffi-lib", action="append", default=[], metavar="SPEC", help="entity programs: link a native FFI implementation (repeatable): a .c/.o/.a/.so path or an ld option such as -lm; with --lib the host program resolves ffi symbols itself")
    c.add_argument("--vulkan", action="store_true", help="entity programs: offload kernels to the GPU via Vulkan compute (GLSL compiled to SPIR-V with glslangValidator at build time; links libvulkan)")
    c.add_argument("--lib", action="store_true", help="entity programs: build a static library (.a + generated .h) exposing kernels and fields for embedding in a host program (no harness main)")
    c.add_argument("--shared", action="store_true", help="entity programs: build a shared library (.so/.dll + generated .h) using library-mode code generation; --ffi-lib implementations are linked in (cannot combine with --lib)")
    c.add_argument("--lib-prefix", default="", metavar="PREFIX", help="with --lib/--shared: prefix every exported symbol with PREFIX_ so multiple Stride libraries can link into one program")

    args = parser.parse_args(argv)

    src_path = Path(args.input)
    try:
        source = src_path.read_text()
        prog = parse(source, str(src_path))
    except StrideError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    except OSError as e:
        print(f"error: cannot read {src_path}: {e}", file=sys.stderr)
        return 1

    if args.vulkan and args.gpu_compute:
        print("error: --vulkan and --gpu-compute are alternative GPU backends; choose one", file=sys.stderr)
        return 1
    if args.vulkan and (args.tune or args.pgo or args.llvm or args.bolt):
        print("error: --vulkan cannot be combined with --tune/--pgo/--llvm/--bolt (SPIR-V compiles once, for the standard GCC path)", file=sys.stderr)
        return 1
    if args.vulkan and prog.world is not None:
        print("error: --vulkan is for entity programs (voxel GPU rendering uses --gpu/--gpu-window)", file=sys.stderr)
        return 1
    if args.shared and args.lib:
        print("error: --shared and --lib are alternatives; choose one", file=sys.stderr)
        return 1
    if args.shared and (args.tune or args.pgo or args.bolt or args.llvm):
        print("error: --shared cannot be combined with --tune/--pgo/--bolt/--llvm (autotuning targets the executable; the LLVM path makes non-PIC objects)", file=sys.stderr)
        return 1
    if args.shared and prog.world is not None:
        print("error: --shared is for entity programs (voxel programs build executables)", file=sys.stderr)
        return 1
    if args.lib_prefix and not (args.lib or args.shared):
        print("error: --lib-prefix requires --lib or --shared", file=sys.stderr)
        return 1
    if args.lib_prefix and not re.fullmatch(r"[A-Za-z_]\w*", args.lib_prefix):
        print(f"error: --lib-prefix {args.lib_prefix!r} is not a valid C identifier prefix", file=sys.stderr)
        return 1

    out_path = Path(args.output)
    build_dir = out_path.parent / "stride_build"
    build_dir.mkdir(parents=True, exist_ok=True)
    c_path = build_dir / (out_path.stem + ".generated.c")
    gpu_libs = _gpu_libs() if (args.gpu or args.gpu_window) else None
    if gpu_libs is not None and args.gpu_window:
        gpu_libs = gpu_libs + ["-l:libX11.so.6"]
    if args.async_streaming:
        gpu_libs = (gpu_libs or []) + ["-pthread"]
    try:
        c_code = gen_c(prog, streaming=args.streaming, gpu=(args.gpu or args.gpu_window), gpu_window=args.gpu_window, async_streaming=args.async_streaming, lib_mode=(args.lib or args.shared), vulkan=args.vulkan, lib_prefix=args.lib_prefix)
    except StrideError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    c_path.write_text(c_code)
    if args.emit_c:
        Path(args.emit_c).write_text(c_code)
        print(f"[stride] generated C -> {args.emit_c}")

    if (args.gpu_compute or args.vulkan) and prog.world is None:
        _be = "Vulkan compute" if args.vulkan else "transform feedback"
        for k in prog.kernels:
            if kernel_has_scatter(k):
                print(f"[stride] warning: kernel {k.name} scatters through a data-dependent index; "
                      f"{_be} cannot scatter, so it runs on CPU (validated, parallel)")
            elif not gpu_eligible(prog, k):
                _ffi_hit = any(re.search(rf"\b{re.escape(_f.name)}\s*\(", _e)
                               for _f in prog.ffi_funcs for _t, _o, _e, _x in k.statements)
                _why = "calls ffi (native C code)" if _ffi_hit else "uses fields/params outside f32/i32/u32"
                print(f"[stride] warning: kernel {k.name} {_why}; "
                      "GPU offload skipped for it (runs on CPU)")
    if args.lib and prog.world is not None:
        print("error: --lib is for entity programs (voxel programs build executables)", file=sys.stderr)
        return 1
    if args.tune and (args.llvm or args.bolt):
        print("error: --tune cannot be combined with --llvm/--bolt (autotuner only searches GCC variants)", file=sys.stderr)
        return 1
    if args.llvm and (args.pgo or args.debug):
        print("error: --llvm cannot be combined with --pgo/--debug", file=sys.stderr)
        return 1
    if args.lib and args.bolt:
        print("error: --bolt is a post-link executable optimization; not applicable to --lib", file=sys.stderr)
        return 1
    if args.bolt and sys.platform == "win32":
        print("error: --bolt unsupported on Windows (PE binaries)", file=sys.stderr)
        return 1
    if args.bolt and args.debug:
        print("error: --bolt cannot be combined with --debug", file=sys.stderr)
        return 1
    if args.lib and (args.tune or args.pgo):
        print("error: --lib cannot be combined with --tune/--pgo (autotuning targets the harness executable; choose build flags explicitly)", file=sys.stderr)
        return 1
    try:
        if args.lib or args.shared:
            lib_variant = Variant(
                parallel=not args.no_parallel,
                simd=not args.no_simd,
                unroll=args.unroll,
                layout=args.layout,
                march=args.march,
                threads=args.threads,
                tile=args.tile,
                gpu_compute=(args.gpu_compute or args.vulkan),
                vulkan=args.vulkan,
                ffi_libs=args.ffi_lib,
                fast_math=args.fast_math,
                debug=args.debug,
                werror=args.werror,
                llvm=args.llvm,
            )
            compile_lib(c_path, out_path, lib_variant, args.cc, shared=args.shared)
            header_path = out_path.with_suffix(".h") if out_path.suffix in (".a", ".so", ".dll", ".dylib") else out_path.with_name(out_path.name + ".h")
            header_path.write_text(gen_lib_header(prog, out_path.stem, args.lib_prefix))
            print(f"[stride] library header -> {header_path}")
            if lib_variant.gpu_compute:
                _libs = _vulkan_libs() if lib_variant.vulkan else _gpu_libs()
                print(f"[stride] note: host program must link {' '.join(_libs)} (GPU-resident kernels)")
        elif args.tune:
            if prog.world is not None:
                autotune_voxel(c_path, out_path, args.cc, args.budget_seconds, args.tune_reps, gpu_libs, pgo=args.pgo)
            else:
                autotune(c_path, out_path, args.cc, args.tune_count, args.tune_iters, args.budget_seconds, pgo=args.pgo)
        else:
            variant = Variant(
                parallel=not args.no_parallel,
                simd=not args.no_simd,
                unroll=args.unroll,
                sec_greedy=args.sec_greedy,
                layout=args.layout,
                march=args.march,
                threads=args.threads,
                tile=args.tile,
                gpu_compute=(args.gpu_compute or args.vulkan),
                vulkan=args.vulkan,
                ffi_libs=args.ffi_lib,
                fast_math=args.fast_math,
                debug=args.debug,
                werror=args.werror,
                llvm=args.llvm,
                bolt=args.bolt,
            )
            if args.pgo:
                compile_c_pgo(c_path, out_path, variant, args.cc, gpu_libs)
            else:
                compile_c(c_path, out_path, variant, args.cc, gpu_libs)
    except StrideError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    print(f"[stride] built {out_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
