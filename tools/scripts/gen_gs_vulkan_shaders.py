#!/usr/bin/env python3
"""
Deterministic SPIR-V 1.0 shader generator for PS2 GSVulkanBackend.
Produces self-contained C++ uint32_t SPIR-V arrays with zero external SDK tools.
"""
from __future__ import annotations

import pathlib
import struct

SPIRV_MAGIC = 0x07230203
SPIRV_VERSION_1_0 = 0x00010000
GENERATOR_ID = 0x00080000

# Opcodes (Khronos SPIR-V 1.0)
OP_EXT_INST_IMPORT = 11
OP_EXT_INST = 12
OP_MEMORY_MODEL = 14
OP_ENTRY_POINT = 15
OP_EXECUTION_MODE = 16
OP_CAPABILITY = 17
OP_TYPE_VOID = 19
OP_TYPE_BOOL = 20
OP_TYPE_INT = 21
OP_TYPE_FLOAT = 22
OP_TYPE_VECTOR = 23
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLED_IMAGE = 27
OP_TYPE_STRUCT = 30
OP_TYPE_POINTER = 32
OP_TYPE_FUNCTION = 33
OP_CONSTANT = 43
OP_CONSTANT_COMPOSITE = 44
OP_FUNCTION = 54
OP_FUNCTION_END = 56
OP_VARIABLE = 59
OP_LOAD = 61
OP_STORE = 62
OP_ACCESS_CHAIN = 65
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72
OP_VECTOR_SHUFFLE = 79
OP_COMPOSITE_CONSTRUCT = 80
OP_COMPOSITE_EXTRACT = 81
OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87
OP_IMAGE_FETCH = 95
OP_CONVERT_F_TO_U = 109
OP_CONVERT_F_TO_S = 110
OP_CONVERT_S_TO_F = 111
OP_CONVERT_U_TO_F = 112
OP_I_ADD = 128
OP_F_ADD = 129
OP_I_SUB = 130
OP_F_SUB = 131
OP_F_MUL = 133
OP_F_DIV = 136
OP_VECTOR_TIMES_SCALAR = 142
OP_I_EQUAL = 170
OP_I_NOT_EQUAL = 171
OP_U_LESS_THAN = 176
OP_U_GREATER_THAN = 172
OP_U_LESS_THAN_EQUAL = 178
OP_U_GREATER_THAN_EQUAL = 174
OP_F_ORD_EQUAL = 180
OP_F_ORD_LESS_THAN = 184
OP_F_ORD_GREATER_THAN = 186
OP_F_ORD_LESS_THAN_EQUAL = 188
OP_F_ORD_GREATER_THAN_EQUAL = 190
OP_SHIFT_RIGHT_LOGICAL = 194
OP_BITWISE_OR = 197
OP_BITWISE_AND = 199
OP_BITCAST = 124
OP_LOGICAL_OR = 166
OP_LOGICAL_AND = 167
OP_LOGICAL_NOT = 168
OP_SELECT = 169
OP_SELECTION_MERGE = 247
OP_LABEL = 248
OP_BRANCH = 249
OP_BRANCH_CONDITIONAL = 250
OP_KILL = 252
OP_RETURN = 253

CAP_SHADER = 1
EXEC_VERTEX = 0
EXEC_FRAGMENT = 4
MODE_ORIGIN_UPPER_LEFT = 7
MODE_DEPTH_REPLACING = 12
MEM_LOGICAL = 0
MEM_GLSL450 = 1

SC_UNIFORM_CONSTANT = 0
SC_INPUT = 1
SC_OUTPUT = 3
SC_FUNCTION = 7
SC_PUSH_CONSTANT = 9

DEC_BLOCK = 2
DEC_BUILTIN = 11
DEC_CENTROID = 16
DEC_LOCATION = 30
DEC_INDEX = 32
DEC_BINDING = 33
DEC_DESCRIPTOR_SET = 34
DEC_OFFSET = 35

BUILTIN_POSITION = 0
BUILTIN_FRAG_COORD = 15
BUILTIN_FRAG_DEPTH = 22
BUILTIN_VERTEX_INDEX = 42
IMAGE_OPERAND_LOD = 0x02
IMAGE_OPERAND_SAMPLE = 0x40

GLSL_FABS = 4
GLSL_FLOOR = 8
GLSL_FMIN = 37
GLSL_FMAX = 40
GLSL_FCLAMP = 43
GLSL_FMIX = 46


def pack_str(s: str) -> list[int]:
    b = s.encode("utf-8") + b"\x00"
    while len(b) % 4 != 0:
        b += b"\x00"
    return [struct.unpack("<I", b[i : i + 4])[0] for i in range(0, len(b), 4)]


class SpvBuilder:
    def __init__(self) -> None:
        self._next_id = 1
        self.caps: list[list[int]] = []
        self.exts: list[list[int]] = []
        self.mem_model: list[int] = []
        self.entry_points: list[list[int]] = []
        self.exec_modes: list[list[int]] = []
        self.decorations: list[list[int]] = []
        self.types_globals: list[list[int]] = []
        self.functions: list[list[int]] = []
        self._types: dict[tuple, int] = {}
        self._consts: dict[tuple, int] = {}

    def new_id(self) -> int:
        i = self._next_id
        self._next_id += 1
        return i

    @staticmethod
    def ins(opcode: int, *words: int) -> list[int]:
        return [((len(words) + 1) << 16) | opcode, *words]

    def capability(self, cap: int) -> None:
        self.caps.append(self.ins(OP_CAPABILITY, cap))

    def ext_import(self, name: str) -> int:
        rid = self.new_id()
        self.exts.append(self.ins(OP_EXT_INST_IMPORT, rid, *pack_str(name)))
        return rid

    def memory_model(self) -> None:
        self.mem_model = self.ins(OP_MEMORY_MODEL, MEM_LOGICAL, MEM_GLSL450)

    def entry_point(self, exec_model: int, fn_id: int, name: str, interfaces: list[int]) -> None:
        self.entry_points.append(self.ins(OP_ENTRY_POINT, exec_model, fn_id, *pack_str(name), *interfaces))

    def exec_mode(self, fn_id: int, mode: int) -> None:
        self.exec_modes.append(self.ins(OP_EXECUTION_MODE, fn_id, mode))

    def decorate(self, target: int, dec: int, *vals: int) -> None:
        self.decorations.append(self.ins(OP_DECORATE, target, dec, *vals))

    def member_decorate(self, struct_ty: int, member: int, dec: int, *vals: int) -> None:
        self.decorations.append(self.ins(OP_MEMBER_DECORATE, struct_ty, member, dec, *vals))

    def t_void(self) -> int:
        k = ("void",)
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_VOID, tid))
            self._types[k] = tid
        return self._types[k]

    def t_bool(self) -> int:
        k = ("bool",)
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_BOOL, tid))
            self._types[k] = tid
        return self._types[k]

    def t_int(self, signed: int = 0) -> int:
        k = ("int", 32, signed)
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_INT, tid, 32, signed))
            self._types[k] = tid
        return self._types[k]

    def t_float(self) -> int:
        k = ("float", 32)
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_FLOAT, tid, 32))
            self._types[k] = tid
        return self._types[k]

    def t_vec(self, elem_ty: int, count: int) -> int:
        k = ("vec", elem_ty, count)
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_VECTOR, tid, elem_ty, count))
            self._types[k] = tid
        return self._types[k]

    def t_sampled_image2d(self) -> int:
        k = ("sampled2d",)
        if k not in self._types:
            ft = self.t_float()
            img = self.new_id()
            # Dim=1 (2D), Depth=0, Arrayed=0, MS=0, Sampled=1, Format=0 (Unknown)
            self.types_globals.append(self.ins(OP_TYPE_IMAGE, img, ft, 1, 0, 0, 0, 1, 0))
            simg = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_SAMPLED_IMAGE, simg, img))
            self._types[k] = simg
        return self._types[k]

    def t_image2d(self) -> int:
        k = ("image2d",)
        if k not in self._types:
            ft = self.t_float()
            img = self.new_id()
            # Dim=1 (2D), Depth=0, Arrayed=0, MS=0, Sampled=1, Format=0 (Unknown)
            self.types_globals.append(self.ins(OP_TYPE_IMAGE, img, ft, 1, 0, 0, 0, 1, 0))
            self._types[k] = img
        return self._types[k]

    def t_image2d_ms(self) -> int:
        k = ("image2dms",)
        if k not in self._types:
            ft = self.t_float()
            img = self.new_id()
            # Dim=1 (2D), Depth=0, Arrayed=0, MS=1, Sampled=1, Format=0 (Unknown)
            self.types_globals.append(self.ins(OP_TYPE_IMAGE, img, ft, 1, 0, 0, 1, 1, 0))
            self._types[k] = img
        return self._types[k]

    def t_struct(self, members: list[int]) -> int:
        tid = self.new_id()
        self.types_globals.append(self.ins(OP_TYPE_STRUCT, tid, *members))
        return tid

    def t_ptr(self, storage_class: int, base_ty: int) -> int:
        k = ("ptr", storage_class, base_ty)
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_POINTER, tid, storage_class, base_ty))
            self._types[k] = tid
        return self._types[k]

    def t_fn(self, ret_ty: int, params: list[int]) -> int:
        k = ("fn", ret_ty, tuple(params))
        if k not in self._types:
            tid = self.new_id()
            self.types_globals.append(self.ins(OP_TYPE_FUNCTION, tid, ret_ty, *params))
            self._types[k] = tid
        return self._types[k]

    def c_u32(self, v: int) -> int:
        v &= 0xFFFFFFFF
        k = ("u32", v)
        if k not in self._consts:
            cid = self.new_id()
            self.types_globals.append(self.ins(OP_CONSTANT, self.t_int(0), cid, v))
            self._consts[k] = cid
        return self._consts[k]

    def c_i32(self, v: int) -> int:
        u = struct.unpack("<I", struct.pack("<i", v))[0]
        k = ("i32", u)
        if k not in self._consts:
            cid = self.new_id()
            self.types_globals.append(self.ins(OP_CONSTANT, self.t_int(1), cid, u))
            self._consts[k] = cid
        return self._consts[k]

    def c_f32(self, v: float) -> int:
        u = struct.unpack("<I", struct.pack("<f", v))[0]
        k = ("f32", u)
        if k not in self._consts:
            cid = self.new_id()
            self.types_globals.append(self.ins(OP_CONSTANT, self.t_float(), cid, u))
            self._consts[k] = cid
        return self._consts[k]

    def c_vec(self, vec_ty: int, elems: list[int]) -> int:
        k = ("cvec", vec_ty, tuple(elems))
        if k not in self._consts:
            cid = self.new_id()
            self.types_globals.append(self.ins(OP_CONSTANT_COMPOSITE, vec_ty, cid, *elems))
            self._consts[k] = cid
        return self._consts[k]

    def g_var(self, storage_class: int, val_ty: int) -> int:
        vid = self.new_id()
        self.types_globals.append(self.ins(OP_VARIABLE, self.t_ptr(storage_class, val_ty), vid, storage_class))
        return vid

    def emit_op(self, opcode: int, *words: int) -> None:
        self.functions.append(self.ins(opcode, *words))

    def op(self, opcode: int, res_ty: int, *args: int) -> int:
        rid = self.new_id()
        self.functions.append(self.ins(opcode, res_ty, rid, *args))
        return rid

    def load(self, res_ty: int, ptr: int) -> int:
        return self.op(OP_LOAD, res_ty, ptr)

    def store(self, ptr: int, val: int) -> None:
        self.emit_op(OP_STORE, ptr, val)

    def access(self, base_ptr: int, elem_ty: int, storage_class: int, *idx_ids: int) -> int:
        return self.op(OP_ACCESS_CHAIN, self.t_ptr(storage_class, elem_ty), base_ptr, *idx_ids)

    def ext(self, ext_id: int, res_ty: int, inst_id: int, *args: int) -> int:
        return self.op(OP_EXT_INST, res_ty, ext_id, inst_id, *args)

    def assemble(self) -> list[int]:
        for idx, ins in enumerate(self.functions):
            if (ins[0] & 0xFFFF) == OP_SELECTION_MERGE:
                if idx + 1 >= len(self.functions) or (self.functions[idx + 1][0] & 0xFFFF) != OP_BRANCH_CONDITIONAL:
                    raise AssertionError(
                        f"SPIR-V violation: OpSelectionMerge at function instruction {idx} "
                        "must immediately precede OpBranchConditional"
                    )
        out = [SPIRV_MAGIC, SPIRV_VERSION_1_0, GENERATOR_ID, self._next_id, 0]
        for block in (self.caps, self.exts, [self.mem_model], self.entry_points, self.exec_modes, self.decorations, self.types_globals, self.functions):
            for ins in block:
                out.extend(ins)
        return out


def declare_push_constants(b: SpvBuilder) -> tuple[int, int, int, int]:
    """
    Shared 64-byte push constant block:
      0: invRtW (f32), 1: invRtH (f32), 2: uvScaleX (f32), 3: uvScaleY (f32),
      4: fogR (f32), 5: fogG (f32), 6: fogB (f32), 7: fixAlphaNorm (f32),
      8: flags (u32), 9: texSizeFlags (u32), 10: clampMinMaxU (u32), 11: clampMinMaxV (u32),
      12: ateAndAlpha (u32), 13: fbmsk (u32), 14: invPhysRtW (f32), 15: invPhysRtH (f32)
    """
    ft = b.t_float()
    ut = b.t_int(0)
    members = [ft] * 8 + [ut] * 5 + [ut, ft, ft]
    pc_struct = b.t_struct(members)
    b.decorate(pc_struct, DEC_BLOCK)
    for idx in range(len(members)):
        b.member_decorate(pc_struct, idx, DEC_OFFSET, idx * 4)
    pc_var = b.g_var(SC_PUSH_CONSTANT, pc_struct)
    return pc_var, pc_struct, ft, ut


def build_vert_shader() -> list[int]:
    b = SpvBuilder()
    b.capability(CAP_SHADER)
    b.ext_import("GLSL.std.450")
    b.memory_model()

    ft = b.t_float()
    ut = b.t_int(0)
    it = b.t_int(1)
    v2 = b.t_vec(ft, 2)
    v3 = b.t_vec(ft, 3)
    v4 = b.t_vec(ft, 4)

    pc_var, _, _, _ = declare_push_constants(b)

    in_pos = b.g_var(SC_INPUT, v2)
    in_z = b.g_var(SC_INPUT, ft)
    in_rgba = b.g_var(SC_INPUT, ut)
    in_stq = b.g_var(SC_INPUT, v3)
    in_fog = b.g_var(SC_INPUT, ft)
    b.decorate(in_pos, DEC_LOCATION, 0)
    b.decorate(in_z, DEC_LOCATION, 1)
    b.decorate(in_rgba, DEC_LOCATION, 2)
    b.decorate(in_stq, DEC_LOCATION, 3)
    b.decorate(in_fog, DEC_LOCATION, 4)

    gl_pv_st = b.t_struct([v4])
    b.decorate(gl_pv_st, DEC_BLOCK)
    b.member_decorate(gl_pv_st, 0, DEC_BUILTIN, BUILTIN_POSITION)
    gl_pv = b.g_var(SC_OUTPUT, gl_pv_st)

    out_col = b.g_var(SC_OUTPUT, v4)
    out_stq = b.g_var(SC_OUTPUT, v3)
    out_fog = b.g_var(SC_OUTPUT, ft)
    b.decorate(out_col, DEC_LOCATION, 0)
    b.decorate(out_stq, DEC_LOCATION, 1)
    b.decorate(out_fog, DEC_LOCATION, 2)

    main_fn = b.new_id()
    b.entry_point(EXEC_VERTEX, main_fn, "main", [in_pos, in_z, in_rgba, in_stq, in_fog, gl_pv, out_col, out_stq, out_fog])

    # Constants
    c_i0 = b.c_i32(0)
    c_i1 = b.c_i32(1)
    c_u8 = b.c_u32(8)
    c_u16 = b.c_u32(16)
    c_u24 = b.c_u32(24)
    c_uFF = b.c_u32(0xFF)
    c_f1 = b.c_f32(1.0)
    c_f2 = b.c_f32(2.0)
    c_inv255 = b.c_f32(1.0 / 255.0)

    fn_ty = b.t_fn(b.t_void(), [])
    b.emit_op(OP_FUNCTION, b.t_void(), main_fn, 0, fn_ty)
    b.emit_op(OP_LABEL, b.new_id())

    pos = b.load(v2, in_pos)
    px = b.op(OP_COMPOSITE_EXTRACT, ft, pos, 0)
    py = b.op(OP_COMPOSITE_EXTRACT, ft, pos, 1)
    pz = b.load(ft, in_z)

    inv_w = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i0))
    inv_h = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i1))

    ndc_x = b.op(OP_F_SUB, ft, b.op(OP_F_MUL, ft, b.op(OP_F_MUL, ft, px, inv_w), c_f2), c_f1)
    ndc_y = b.op(OP_F_SUB, ft, b.op(OP_F_MUL, ft, b.op(OP_F_MUL, ft, py, inv_h), c_f2), c_f1)
    out_p = b.op(OP_COMPOSITE_CONSTRUCT, v4, ndc_x, ndc_y, pz, c_f1)
    b.store(b.access(gl_pv, v4, SC_OUTPUT, c_i0), out_p)

    pk = b.load(ut, in_rgba)
    ur = b.op(OP_BITWISE_AND, ut, pk, c_uFF)
    ug = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, pk, c_u8), c_uFF)
    ub = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, pk, c_u16), c_uFF)
    ua = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, pk, c_u24), c_uFF)
    fr = b.op(OP_F_MUL, ft, b.op(OP_CONVERT_U_TO_F, ft, ur), c_inv255)
    fg = b.op(OP_F_MUL, ft, b.op(OP_CONVERT_U_TO_F, ft, ug), c_inv255)
    fb = b.op(OP_F_MUL, ft, b.op(OP_CONVERT_U_TO_F, ft, ub), c_inv255)
    fa = b.op(OP_F_MUL, ft, b.op(OP_CONVERT_U_TO_F, ft, ua), c_inv255)
    b.store(out_col, b.op(OP_COMPOSITE_CONSTRUCT, v4, fr, fg, fb, fa))
    b.store(out_stq, b.load(v3, in_stq))
    b.store(out_fog, b.load(ft, in_fog))

    b.emit_op(OP_RETURN)
    b.emit_op(OP_FUNCTION_END)
    return b.assemble()


def build_frag_shader() -> list[int]:
    b = SpvBuilder()
    b.capability(CAP_SHADER)
    glsl = b.ext_import("GLSL.std.450")
    b.memory_model()

    bt = b.t_bool()
    ft = b.t_float()
    ut = b.t_int(0)
    it = b.t_int(1)
    v2 = b.t_vec(ft, 2)
    v3 = b.t_vec(ft, 3)
    v4 = b.t_vec(ft, 4)
    s2d = b.t_sampled_image2d()

    pc_var, _, _, _ = declare_push_constants(b)
    u_tex = b.g_var(SC_UNIFORM_CONSTANT, s2d)
    b.decorate(u_tex, DEC_DESCRIPTOR_SET, 0)
    b.decorate(u_tex, DEC_BINDING, 0)
    u_dst = b.g_var(SC_UNIFORM_CONSTANT, s2d)
    b.decorate(u_dst, DEC_DESCRIPTOR_SET, 0)
    b.decorate(u_dst, DEC_BINDING, 1)

    in_col = b.g_var(SC_INPUT, v4)
    in_stq = b.g_var(SC_INPUT, v3)
    in_fog = b.g_var(SC_INPUT, ft)
    in_frag_coord = b.g_var(SC_INPUT, v4)
    b.decorate(in_col, DEC_LOCATION, 0)
    b.decorate(in_col, DEC_CENTROID)
    b.decorate(in_stq, DEC_LOCATION, 1)
    b.decorate(in_stq, DEC_CENTROID)
    b.decorate(in_fog, DEC_LOCATION, 2)
    b.decorate(in_fog, DEC_CENTROID)
    b.decorate(in_frag_coord, DEC_BUILTIN, BUILTIN_FRAG_COORD)

    out_col = b.g_var(SC_OUTPUT, v4)
    out_blend = b.g_var(SC_OUTPUT, v4)
    b.decorate(out_col, DEC_LOCATION, 0)
    b.decorate(out_col, DEC_INDEX, 0)
    b.decorate(out_blend, DEC_LOCATION, 0)
    b.decorate(out_blend, DEC_INDEX, 1)

    main_fn = b.new_id()
    b.entry_point(EXEC_FRAGMENT, main_fn, "main", [in_col, in_stq, in_fog, in_frag_coord, out_col, out_blend])
    b.exec_mode(main_fn, MODE_ORIGIN_UPPER_LEFT)

    # Pre-create all constants & pointer types before OpFunction
    c_i2 = b.c_i32(2)
    c_i3 = b.c_i32(3)
    c_i4 = b.c_i32(4)
    c_i5 = b.c_i32(5)
    c_i6 = b.c_i32(6)
    c_i7 = b.c_i32(7)
    c_i8 = b.c_i32(8)
    c_i9 = b.c_i32(9)
    c_i10 = b.c_i32(10)
    c_i11 = b.c_i32(11)
    c_i12 = b.c_i32(12)
    c_i13 = b.c_i32(13)
    c_i14 = b.c_i32(14)
    c_i15 = b.c_i32(15)

    c_u0 = b.c_u32(0)
    c_u1 = b.c_u32(1)
    c_u2 = b.c_u32(2)
    c_u3 = b.c_u32(3)
    c_u4 = b.c_u32(4)
    c_u5 = b.c_u32(5)
    c_u6 = b.c_u32(6)
    c_u7 = b.c_u32(7)
    c_u8 = b.c_u32(8)
    c_u12 = b.c_u32(12)
    c_u13 = b.c_u32(13)
    c_u16 = b.c_u32(16)
    c_u18 = b.c_u32(18)
    c_u20 = b.c_u32(20)
    c_u22 = b.c_u32(22)
    c_u24 = b.c_u32(24)
    c_u27 = b.c_u32(27)
    c_u28 = b.c_u32(28)
    c_u80 = b.c_u32(0x80)
    c_uFF = b.c_u32(0xFF)
    c_uFFF = b.c_u32(0xFFF)
    c_uFFFF = b.c_u32(0xFFFF)

    c_flag_tme = b.c_u32(1 << 0)
    c_flag_fst = b.c_u32(1 << 1)
    c_flag_tcc = b.c_u32(1 << 2)
    c_flag_fge = b.c_u32(1 << 5)
    c_flag_ate = b.c_u32(1 << 6)
    c_flag_fba = b.c_u32(1 << 7)
    c_flag_fb24 = b.c_u32(1 << 8)
    c_flag_pabe = b.c_u32(1 << 9)
    c_flag_premul = b.c_u32(1 << 10)
    c_flag_tex24 = b.c_u32(1 << 11)
    c_flag_texa_aem = b.c_u32(1 << 12)
    c_flag_clamp_edge_u = b.c_u32(1 << 25)
    c_flag_clamp_edge_v = b.c_u32(1 << 26)
    c_uRegMask = b.c_u32(0xA)

    c_f0 = b.c_f32(0.0)
    c_f05 = b.c_f32(0.5)
    c_f1 = b.c_f32(1.0)
    c_fOneMinusEps = b.c_f32(1.0 - 1.0e-5)
    c_fEps = b.c_f32(1.0e-20)
    c_fRgbEps = b.c_f32(0.5 / 255.0)
    c_f255 = b.c_f32(255.0)
    c_fInv255 = b.c_f32(1.0 / 255.0)
    c_f128Norm = b.c_f32(128.0 / 255.0)
    c_fPabeThresh = b.c_f32(127.5 / 255.0)
    c_f255_128 = b.c_f32(255.0 / 128.0)
    c_v3Zero = b.c_vec(v3, [c_f0, c_f0, c_f0])
    c_v3One = b.c_vec(v3, [c_f1, c_f1, c_f1])
    c_v4Zero = b.c_vec(v4, [c_f0, c_f0, c_f0, c_f0])

    # Pre-declare function-local variable pointer types
    p_fn_v4 = b.t_ptr(SC_FUNCTION, v4)

    fn_ty = b.t_fn(b.t_void(), [])
    b.emit_op(OP_FUNCTION, b.t_void(), main_fn, 0, fn_ty)
    b.emit_op(OP_LABEL, b.new_id())

    # Function variables MUST appear in entry block right after OpLabel
    col_var = b.op(OP_VARIABLE, p_fn_v4, SC_FUNCTION)
    col_out_var = b.op(OP_VARIABLE, p_fn_v4, SC_FUNCTION)
    blend_out_var = b.op(OP_VARIABLE, p_fn_v4, SC_FUNCTION)
    b.store(col_var, b.load(v4, in_col))

    flags = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i8))
    uv_sx = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i2))
    uv_sy = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i3))

    def has_flag(mask_id: int) -> int:
        return b.op(OP_I_NOT_EQUAL, bt, b.op(OP_BITWISE_AND, ut, flags, mask_id), c_u0)

    def v3_of(v: int) -> int:
        return b.op(OP_VECTOR_SHUFFLE, v3, v, v, 0, 1, 2)

    b3 = b.t_vec(bt, 3)

    def select_v3(cond_b: int, t_val: int, f_val: int) -> int:
        cond_v3 = b.op(OP_COMPOSITE_CONSTRUCT, b3, cond_b, cond_b, cond_b)
        return b.op(OP_SELECT, v3, cond_v3, t_val, f_val)

    def v4_from3_a(rgb: int, a: int) -> int:
        r = b.op(OP_COMPOSITE_EXTRACT, ft, rgb, 0)
        g = b.op(OP_COMPOSITE_EXTRACT, ft, rgb, 1)
        bl = b.op(OP_COMPOSITE_EXTRACT, ft, rgb, 2)
        return b.op(OP_COMPOSITE_CONSTRUCT, v4, r, g, bl, a)

    # 1. Texture fetch & combine
    tme_lbl = b.new_id()
    tme_merge = b.new_id()
    tme_cond = has_flag(c_flag_tme)
    b.emit_op(OP_SELECTION_MERGE, tme_merge, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, tme_cond, tme_lbl, tme_merge)
    b.emit_op(OP_LABEL, tme_lbl)

    stq = b.load(v3, in_stq)
    st = b.op(OP_VECTOR_SHUFFLE, v2, stq, stq, 0, 1)
    qv = b.op(OP_COMPOSITE_EXTRACT, ft, stq, 2)
    q_abs = b.ext(glsl, ft, GLSL_FABS, qv)
    safe_q = b.op(OP_SELECT, ft, b.op(OP_F_ORD_GREATER_THAN, bt, q_abs, c_fEps), qv, c_f1)
    uv_stq = b.op(OP_VECTOR_TIMES_SCALAR, v2, st, b.op(OP_F_DIV, ft, c_f1, safe_q))
    is_fst = has_flag(c_flag_fst)
    ux = b.op(OP_SELECT, ft, is_fst, b.op(OP_COMPOSITE_EXTRACT, ft, st, 0), b.op(OP_COMPOSITE_EXTRACT, ft, uv_stq, 0))
    vy = b.op(OP_SELECT, ft, is_fst, b.op(OP_COMPOSITE_EXTRACT, ft, st, 1), b.op(OP_COMPOSITE_EXTRACT, ft, uv_stq, 1))
    uv = b.op(OP_COMPOSITE_CONSTRUCT, v2, b.op(OP_F_MUL, ft, ux, uv_sx), b.op(OP_F_MUL, ft, vy, uv_sy))

    # Optional RegionClamp / RegionRepeat handling when wrapU>=2 or wrapV>=2
    tsf = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i9))
    has_region = b.op(OP_I_NOT_EQUAL, bt, b.op(OP_BITWISE_AND, ut, tsf, c_uRegMask), c_u0)
    uv_x = b.op(OP_COMPOSITE_EXTRACT, ft, uv, 0)
    uv_y = b.op(OP_COMPOSITE_EXTRACT, ft, uv, 1)
    tw_u = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u4), c_uFFF))
    th_u = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u16), c_uFFF))
    t_scale_y_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u28))
    t_scale_y = b.ext(glsl, ft, GLSL_FMAX, t_scale_y_raw, c_f1)
    t_scale_x_u = b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u28)
    has_scale_x = b.op(OP_I_NOT_EQUAL, bt, t_scale_x_u, c_u0)
    t_scale_x = b.op(OP_SELECT, ft, has_scale_x, b.op(OP_CONVERT_U_TO_F, ft, t_scale_x_u), t_scale_y)
    half_phys_u = b.op(OP_F_DIV, ft, c_f05, t_scale_x)
    half_phys_v = b.op(OP_F_DIV, ft, c_f05, t_scale_y)
    wrap_u = b.op(OP_BITWISE_AND, ut, tsf, c_u3)
    wrap_v = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u2), c_u3)
    cmm_u = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i10))
    cmm_v = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i11))
    min_u_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, cmm_u, c_uFFFF))
    max_u_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_u, c_u16))
    min_v_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, cmm_v, c_uFFFF))
    max_v_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_v, c_u16))
    min_u_f = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, min_u_raw, half_phys_u), tw_u)
    max_u_f0 = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, max_u_raw, c_f1), half_phys_u), tw_u)
    max_u_f = b.ext(glsl, ft, GLSL_FMAX, max_u_f0, min_u_f)
    min_v_f = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, min_v_raw, half_phys_v), th_u)
    max_v_f0 = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, max_v_raw, c_f1), half_phys_v), th_u)
    max_v_f = b.ext(glsl, ft, GLSL_FMAX, max_v_f0, min_v_f)
    clamped_ux = b.ext(glsl, ft, GLSL_FCLAMP, uv_x, min_u_f, max_u_f)
    clamped_vy = b.ext(glsl, ft, GLSL_FCLAMP, uv_y, min_v_f, max_v_f)
    # RegionRepeat (wrap == 3): (((floor(uv * texSize) & min) | max) + fract(uv * texSize)) / texSize
    u_px = b.op(OP_F_MUL, ft, uv_x, tw_u)
    v_px = b.op(OP_F_MUL, ft, uv_y, th_u)
    u_floor = b.ext(glsl, ft, GLSL_FLOOR, u_px)
    v_floor = b.ext(glsl, ft, GLSL_FLOOR, v_px)
    u_frac = b.ext(glsl, ft, GLSL_FCLAMP, b.op(OP_F_SUB, ft, u_px, u_floor), c_f0, c_fOneMinusEps)
    v_frac = b.ext(glsl, ft, GLSL_FCLAMP, b.op(OP_F_SUB, ft, v_px, v_floor), c_f0, c_fOneMinusEps)
    ux_px_i = b.op(OP_BITCAST, ut, b.op(OP_CONVERT_F_TO_S, it, u_floor))
    vy_px_i = b.op(OP_BITCAST, ut, b.op(OP_CONVERT_F_TO_S, it, v_floor))
    rr_ux_i = b.op(OP_BITWISE_OR, ut, b.op(OP_BITWISE_AND, ut, ux_px_i, b.op(OP_BITWISE_AND, ut, cmm_u, c_uFFFF)), b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_u, c_u16))
    rr_vy_i = b.op(OP_BITWISE_OR, ut, b.op(OP_BITWISE_AND, ut, vy_px_i, b.op(OP_BITWISE_AND, ut, cmm_v, c_uFFFF)), b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_v, c_u16))
    rr_ux_f_raw = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, b.op(OP_CONVERT_U_TO_F, ft, rr_ux_i), u_frac), tw_u)
    rr_vy_f_raw = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, b.op(OP_CONVERT_U_TO_F, ft, rr_vy_i), v_frac), th_u)
    edge_max_u = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, min_u_raw, c_f1), half_phys_u), tw_u)
    edge_max_v = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, min_v_raw, c_f1), half_phys_v), th_u)
    rr_ux_f = b.op(OP_SELECT, ft, has_flag(c_flag_clamp_edge_u), b.ext(glsl, ft, GLSL_FMIN, rr_ux_f_raw, edge_max_u), rr_ux_f_raw)
    rr_vy_f = b.op(OP_SELECT, ft, has_flag(c_flag_clamp_edge_v), b.ext(glsl, ft, GLSL_FMIN, rr_vy_f_raw, edge_max_v), rr_vy_f_raw)
    is_rc_u = b.op(OP_I_EQUAL, bt, wrap_u, c_u2)
    is_rc_v = b.op(OP_I_EQUAL, bt, wrap_v, c_u2)
    is_rr_u = b.op(OP_I_EQUAL, bt, wrap_u, c_u3)
    is_rr_v = b.op(OP_I_EQUAL, bt, wrap_v, c_u3)
    uv_x = b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rr_u), rr_ux_f, b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rc_u), clamped_ux, uv_x))
    uv_y = b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rr_v), rr_vy_f, b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rc_v), clamped_vy, uv_y))
    uv_final = b.op(OP_COMPOSITE_CONSTRUCT, v2, uv_x, uv_y)

    loaded_tex = b.load(s2d, u_tex)
    tex_col = b.op(OP_IMAGE_SAMPLE_IMPLICIT_LOD, v4, loaded_tex, uv_final)

    cur_col = b.load(v4, col_var)
    cur_rgb = v3_of(cur_col)
    cur_a = b.op(OP_COMPOSITE_EXTRACT, ft, cur_col, 3)
    tex_rgb = v3_of(tex_col)
    tex_a_raw = b.op(OP_COMPOSITE_EXTRACT, ft, tex_col, 3)

    # GS_PSM_CT24 textures derive alpha from TEXA (TA0 / AEM) rather than VRAM byte 3
    ta0_u = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u16), c_uFF)
    ta0_f = b.op(OP_F_DIV, ft, b.op(OP_CONVERT_U_TO_F, ft, ta0_u), c_f255)
    r_z = b.op(OP_F_ORD_LESS_THAN, bt, b.op(OP_COMPOSITE_EXTRACT, ft, tex_rgb, 0), c_fRgbEps)
    g_z = b.op(OP_F_ORD_LESS_THAN, bt, b.op(OP_COMPOSITE_EXTRACT, ft, tex_rgb, 1), c_fRgbEps)
    b_z = b.op(OP_F_ORD_LESS_THAN, bt, b.op(OP_COMPOSITE_EXTRACT, ft, tex_rgb, 2), c_fRgbEps)
    rgb_z = b.op(OP_LOGICAL_AND, bt, b.op(OP_LOGICAL_AND, bt, r_z, g_z), b_z)
    aem_zero = b.op(OP_LOGICAL_AND, bt, has_flag(c_flag_texa_aem), rgb_z)
    tex24_a = b.op(OP_SELECT, ft, aem_zero, c_f0, ta0_f)
    tex_a = b.op(OP_SELECT, ft, has_flag(c_flag_tex24), tex24_a, tex_a_raw)

    tfx = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u3), c_u3)
    is_decal = b.op(OP_I_EQUAL, bt, tfx, c_u1)
    is_hi = b.op(OP_U_GREATER_THAN_EQUAL, bt, tfx, c_u2)
    is_hi1 = b.op(OP_I_EQUAL, bt, tfx, c_u2)
    tcc = has_flag(c_flag_tcc)

    mod_rgb_raw = b.op(OP_VECTOR_TIMES_SCALAR, v3, b.op(OP_F_MUL, v3, cur_rgb, tex_rgb), c_f255_128)
    mod_rgb = b.ext(glsl, v3, GLSL_FMIN, mod_rgb_raw, c_v3One)
    mod_a = b.ext(glsl, ft, GLSL_FMIN, b.op(OP_F_MUL, ft, b.op(OP_F_MUL, ft, cur_a, tex_a), c_f255_128), c_f1)
    hi_rgb = b.ext(glsl, v3, GLSL_FMIN, b.op(OP_F_ADD, v3, mod_rgb_raw, b.op(OP_COMPOSITE_CONSTRUCT, v3, cur_a, cur_a, cur_a)), c_v3One)
    hi1_a = b.ext(glsl, ft, GLSL_FMIN, b.op(OP_F_ADD, ft, cur_a, tex_a), c_f1)

    res_rgb = select_v3(is_decal, tex_rgb, select_v3(is_hi, hi_rgb, mod_rgb))
    dec_or_mod_a = b.op(OP_SELECT, ft, is_decal, tex_a, mod_a)
    tcc_a = b.op(OP_SELECT, ft, is_hi, b.op(OP_SELECT, ft, is_hi1, hi1_a, tex_a), dec_or_mod_a)
    res_a = b.op(OP_SELECT, ft, tcc, tcc_a, cur_a)
    b.store(col_var, v4_from3_a(res_rgb, res_a))

    b.emit_op(OP_BRANCH, tme_merge)
    b.emit_op(OP_LABEL, tme_merge)

    # 2. Alpha test (ate)
    ate_lbl = b.new_id()
    ate_merge = b.new_id()
    ate_cond = has_flag(c_flag_ate)
    b.emit_op(OP_SELECTION_MERGE, ate_merge, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, ate_cond, ate_lbl, ate_merge)
    b.emit_op(OP_LABEL, ate_lbl)

    ate_p = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i12))
    atst = b.op(OP_BITWISE_AND, ut, ate_p, c_u7)
    aref_u = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p, c_u8), c_uFF)
    aref_f = b.op(OP_CONVERT_U_TO_F, ft, aref_u)
    col_now = b.load(v4, col_var)
    a_cur = b.op(OP_COMPOSITE_EXTRACT, ft, col_now, 3)
    a255 = b.ext(glsl, ft, GLSL_FLOOR, b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, a_cur, c_f255), c_f05))

    p0 = b.op(OP_I_EQUAL, bt, c_u0, c_u1) # false
    p1 = b.op(OP_I_EQUAL, bt, c_u0, c_u0) # true
    p2 = b.op(OP_F_ORD_LESS_THAN, bt, a255, aref_f)
    p3 = b.op(OP_F_ORD_LESS_THAN_EQUAL, bt, a255, aref_f)
    p4 = b.op(OP_F_ORD_LESS_THAN, bt, b.ext(glsl, ft, GLSL_FABS, b.op(OP_F_SUB, ft, a255, aref_f)), c_f05)
    p5 = b.op(OP_F_ORD_GREATER_THAN_EQUAL, bt, a255, aref_f)
    p6 = b.op(OP_F_ORD_GREATER_THAN, bt, a255, aref_f)
    p7 = b.op(OP_LOGICAL_NOT, bt, p4)

    p01 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u0), p0, p1)
    p23 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u2), p2, p3)
    p45 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u4), p4, p5)
    p67 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u6), p6, p7)
    p03 = b.op(OP_SELECT, bt, b.op(OP_U_LESS_THAN, bt, atst, c_u2), p01, p23)
    p47 = b.op(OP_SELECT, bt, b.op(OP_U_LESS_THAN, bt, atst, c_u6), p45, p67)
    ate_pass = b.op(OP_SELECT, bt, b.op(OP_U_LESS_THAN, bt, atst, c_u4), p03, p47)

    kill_lbl = b.new_id()
    keep_lbl = b.new_id()
    b.emit_op(OP_SELECTION_MERGE, keep_lbl, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, ate_pass, keep_lbl, kill_lbl)
    b.emit_op(OP_LABEL, kill_lbl)
    b.emit_op(OP_KILL)
    b.emit_op(OP_LABEL, keep_lbl)

    b.emit_op(OP_BRANCH, ate_merge)
    b.emit_op(OP_LABEL, ate_merge)

    # 3. Fog (fge)
    fge_lbl = b.new_id()
    fge_merge = b.new_id()
    fge_cond = has_flag(c_flag_fge)
    b.emit_op(OP_SELECTION_MERGE, fge_merge, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, fge_cond, fge_lbl, fge_merge)
    b.emit_op(OP_LABEL, fge_lbl)

    fr = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i4))
    fg = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i5))
    fb = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i6))
    fog_rgb = b.op(OP_COMPOSITE_CONSTRUCT, v3, fr, fg, fb)
    fv = b.load(ft, in_fog)
    fvec = b.op(OP_COMPOSITE_CONSTRUCT, v3, fv, fv, fv)
    col_pre_fog = b.load(v4, col_var)
    mixed_rgb = b.ext(glsl, v3, GLSL_FMIX, fog_rgb, v3_of(col_pre_fog), fvec)
    b.store(col_var, v4_from3_a(mixed_rgb, b.op(OP_COMPOSITE_EXTRACT, ft, col_pre_fog, 3)))

    b.emit_op(OP_BRANCH, fge_merge)
    b.emit_op(OP_LABEL, fge_merge)

    # 4. Dual-source outputs (outColor + outBlend) & Mode 7 DstShaderBlend
    fin = b.load(v4, col_var)
    fin_rgb = v3_of(fin)
    fin_a = b.op(OP_COMPOSITE_EXTRACT, ft, fin, 3)

    ate_p2 = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i12))
    csel = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p2, c_u24), c_u3)
    fix_a = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i7))
    ps2_src_a = b.op(OP_F_MUL, ft, fin_a, c_f255_128)
    c_raw = b.op(OP_SELECT, ft, b.op(OP_U_GREATER_THAN_EQUAL, bt, csel, c_u2), fix_a, ps2_src_a)

    # PABE: if pabe flag set and col.a < 0x80 (127.5/255), blend bypassed (opaque write)
    pabe_fail = b.op(OP_LOGICAL_AND, bt, has_flag(c_flag_pabe), b.op(OP_F_ORD_LESS_THAN, bt, fin_a, c_fPabeThresh))

    # FBA & FB24 output alpha preservation: bitwise (a_255 | 0x80) / 255.0
    fin_a_255_f = b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, fin_a, c_f255), c_f05)), c_f0, c_f255)
    fin_a_255_u = b.op(OP_CONVERT_F_TO_U, ut, fin_a_255_f)
    fba_a = b.op(OP_F_MUL, ft, b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_OR, ut, fin_a_255_u, c_u80)), c_fInv255)
    out_a = b.op(OP_SELECT, ft, has_flag(c_flag_fb24), c_f128Norm, b.op(OP_SELECT, ft, has_flag(c_flag_fba), fba_a, fin_a))

    src_blend_mode = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u13), c_u7)
    is_mode7 = b.op(OP_I_EQUAL, bt, src_blend_mode, c_u7)

    m7_lbl = b.new_id()
    hw_lbl = b.new_id()
    blend_merge = b.new_id()
    b.emit_op(OP_SELECTION_MERGE, blend_merge, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, is_mode7, m7_lbl, hw_lbl)

    # Mode 7: u_dst shader blend + bitwise fbmsk
    b.emit_op(OP_LABEL, m7_lbl)
    fc = b.load(v4, in_frag_coord)
    inv_pw = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i14))
    inv_ph = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i15))
    dst_uv = b.op(OP_COMPOSITE_CONSTRUCT, v2,
                  b.op(OP_F_MUL, ft, b.op(OP_COMPOSITE_EXTRACT, ft, fc, 0), inv_pw),
                  b.op(OP_F_MUL, ft, b.op(OP_COMPOSITE_EXTRACT, ft, fc, 1), inv_ph))
    dst_col = b.op(OP_IMAGE_SAMPLE_IMPLICIT_LOD, v4, b.load(s2d, u_dst), dst_uv)
    dst_rgb = v3_of(dst_col)
    dst_a = b.op(OP_COMPOSITE_EXTRACT, ft, dst_col, 3)

    c_dst_a = b.op(OP_SELECT, ft, has_flag(c_flag_fb24), c_f1, b.op(OP_F_MUL, ft, dst_a, c_f255_128))
    c_m7 = b.op(OP_SELECT, ft, b.op(OP_I_EQUAL, bt, csel, c_u1), c_dst_a, c_raw)

    asel = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p2, c_u16), c_u3)
    bsel = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p2, c_u18), c_u3)
    dsel = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p2, c_u20), c_u3)
    has_abe_m7 = b.op(OP_I_NOT_EQUAL, bt, b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p2, c_u22), c_u1), c_u0)

    a_rgb = select_v3(b.op(OP_I_EQUAL, bt, asel, c_u0), fin_rgb, select_v3(b.op(OP_I_EQUAL, bt, asel, c_u1), dst_rgb, c_v3Zero))
    b_rgb_sel = select_v3(b.op(OP_I_EQUAL, bt, bsel, c_u0), fin_rgb, select_v3(b.op(OP_I_EQUAL, bt, bsel, c_u1), dst_rgb, c_v3Zero))
    d_rgb_sel = select_v3(b.op(OP_I_EQUAL, bt, dsel, c_u0), fin_rgb, select_v3(b.op(OP_I_EQUAL, bt, dsel, c_u1), dst_rgb, c_v3Zero))
    blended_m7 = b.ext(glsl, v3, GLSL_FCLAMP,
                       b.op(OP_F_ADD, v3, b.op(OP_VECTOR_TIMES_SCALAR, v3, b.op(OP_F_SUB, v3, a_rgb, b_rgb_sel), c_m7), d_rgb_sel),
                       c_v3Zero, c_v3One)
    do_blend_m7 = b.op(OP_LOGICAL_AND, bt, has_abe_m7, b.op(OP_LOGICAL_NOT, bt, pabe_fail))
    post_rgb_m7 = select_v3(do_blend_m7, blended_m7, fin_rgb)
    post_col_m7 = v4_from3_a(post_rgb_m7, out_a)

    fbmsk_u = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i13))
    has_fbmsk = b.op(OP_I_NOT_EQUAL, bt, fbmsk_u, c_u0)

    def apply_chan_fbmsk(ch_idx: int, s_val: int, d_val: int) -> int:
        shift_u = [c_u0, c_u8, c_u16, c_u24][ch_idx]
        m_byte = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, fbmsk_u, shift_u), c_uFF)
        inv_m = b.op(OP_I_SUB, ut, c_uFF, m_byte)
        s_u = b.op(OP_CONVERT_F_TO_U, ut, b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, s_val, c_f255), c_f05)), c_f0, c_f255))
        d_u = b.op(OP_CONVERT_F_TO_U, ut, b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, d_val, c_f255), c_f05)), c_f0, c_f255))
        masked_u = b.op(OP_BITWISE_OR, ut, b.op(OP_BITWISE_AND, ut, s_u, inv_m), b.op(OP_BITWISE_AND, ut, d_u, m_byte))
        masked_f = b.op(OP_F_MUL, ft, b.op(OP_CONVERT_U_TO_F, ft, masked_u), c_fInv255)
        return b.op(OP_SELECT, ft, has_fbmsk, masked_f, s_val)

    m7_r = apply_chan_fbmsk(0, b.op(OP_COMPOSITE_EXTRACT, ft, post_col_m7, 0), b.op(OP_COMPOSITE_EXTRACT, ft, dst_col, 0))
    m7_g = apply_chan_fbmsk(1, b.op(OP_COMPOSITE_EXTRACT, ft, post_col_m7, 1), b.op(OP_COMPOSITE_EXTRACT, ft, dst_col, 1))
    m7_b = apply_chan_fbmsk(2, b.op(OP_COMPOSITE_EXTRACT, ft, post_col_m7, 2), b.op(OP_COMPOSITE_EXTRACT, ft, dst_col, 2))
    m7_a = apply_chan_fbmsk(3, b.op(OP_COMPOSITE_EXTRACT, ft, post_col_m7, 3), b.op(OP_COMPOSITE_EXTRACT, ft, dst_col, 3))
    b.store(col_out_var, b.op(OP_COMPOSITE_CONSTRUCT, v4, m7_r, m7_g, m7_b, m7_a))
    b.store(blend_out_var, c_v4Zero)
    b.emit_op(OP_BRANCH, blend_merge)

    # Modes 0..6: dual-source hardware blend
    b.emit_op(OP_LABEL, hw_lbl)
    is_m0 = b.op(OP_I_EQUAL, bt, src_blend_mode, c_u0)
    is_m2 = b.op(OP_I_EQUAL, bt, src_blend_mode, c_u2)
    is_m3 = b.op(OP_I_EQUAL, bt, src_blend_mode, c_u3)
    is_m4 = b.op(OP_I_EQUAL, bt, src_blend_mode, c_u4)
    is_m5 = b.op(OP_I_EQUAL, bt, src_blend_mode, c_u5)
    is_m2_or_3 = b.op(OP_LOGICAL_OR, bt, is_m2, is_m3)
    is_m4_or_5 = b.op(OP_LOGICAL_OR, bt, is_m4, is_m5)

    c_clamped = b.ext(glsl, ft, GLSL_FCLAMP, c_raw, c_f0, c_f1)
    one_minus_c_clamped = b.ext(glsl, ft, GLSL_FCLAMP, b.op(OP_F_SUB, ft, c_f1, c_raw), c_f0, c_f1)

    premul_scale = b.op(OP_SELECT, ft, is_m3, b.op(OP_F_ADD, ft, c_f1, c_raw), c_raw)
    premul_rgb_raw = b.ext(glsl, v3, GLSL_FMIN, b.op(OP_VECTOR_TIMES_SCALAR, v3, fin_rgb, premul_scale), c_v3One)
    use_premul = b.op(OP_LOGICAL_AND, bt, is_m2_or_3, b.op(OP_LOGICAL_NOT, bt, pabe_fail))
    hw_out_rgb = select_v3(use_premul, premul_rgb_raw, fin_rgb)

    b_rgb_s = b.op(OP_SELECT, ft, is_m2_or_3, c_f1,
                   b.op(OP_SELECT, ft, pabe_fail, c_f1,
                        b.op(OP_SELECT, ft, is_m4_or_5, c_f0, c_clamped)))
    b_a_active = b.op(OP_SELECT, ft, is_m2, c_f1,
                      b.op(OP_SELECT, ft, is_m4, one_minus_c_clamped, c_clamped))
    b_a_fail = b.op(OP_SELECT, ft, is_m0, c_f1, c_f0)
    b_a = b.op(OP_SELECT, ft, pabe_fail, b_a_fail, b_a_active)

    b.store(col_out_var, v4_from3_a(hw_out_rgb, out_a))
    b.store(blend_out_var, b.op(OP_COMPOSITE_CONSTRUCT, v4, b_rgb_s, b_rgb_s, b_rgb_s, b_a))
    b.emit_op(OP_BRANCH, blend_merge)

    b.emit_op(OP_LABEL, blend_merge)
    b.store(out_col, b.load(v4, col_out_var))
    b.store(out_blend, b.load(v4, blend_out_var))

    b.emit_op(OP_RETURN)
    b.emit_op(OP_FUNCTION_END)
    return b.assemble()


def build_depth_blit_vert_shader() -> list[int]:
    """Fullscreen triangle vertex shader using gl_VertexIndex (0,1,2)."""
    b = SpvBuilder()
    b.capability(CAP_SHADER)
    b.memory_model()
    vt = b.t_void()
    bt = b.t_bool()
    it = b.t_int(1)
    ft = b.t_float()
    v4 = b.t_vec(ft, 4)

    in_vidx = b.g_var(SC_INPUT, it)
    b.decorate(in_vidx, DEC_BUILTIN, BUILTIN_VERTEX_INDEX)

    out_pos_struct = b.t_struct([v4])
    b.decorate(out_pos_struct, DEC_BLOCK)
    b.member_decorate(out_pos_struct, 0, DEC_BUILTIN, BUILTIN_POSITION)
    out_per_vert = b.g_var(SC_OUTPUT, out_pos_struct)

    main_fn = b.new_id()
    b.entry_point(EXEC_VERTEX, main_fn, "main", [in_vidx, out_per_vert])

    c_i0 = b.c_i32(0)
    c_i1 = b.c_i32(1)
    c_i2 = b.c_i32(2)
    c_f0 = b.c_f32(0.0)
    c_f1 = b.c_f32(1.0)
    c_fm1 = b.c_f32(-1.0)
    c_f3 = b.c_f32(3.0)
    ptr_out_v4 = b.t_ptr(SC_OUTPUT, v4)

    fn_ty = b.t_fn(vt, [])
    b.emit_op(OP_FUNCTION, vt, main_fn, 0, fn_ty)
    b.emit_op(OP_LABEL, b.new_id())

    vidx = b.load(it, in_vidx)
    is_1 = b.op(OP_I_EQUAL, bt, vidx, c_i1)
    is_2 = b.op(OP_I_EQUAL, bt, vidx, c_i2)
    px = b.op(OP_SELECT, ft, is_1, c_f3, c_fm1)
    py = b.op(OP_SELECT, ft, is_2, c_f3, c_fm1)
    pos = b.op(OP_COMPOSITE_CONSTRUCT, v4, px, py, c_f0, c_f1)
    b.store(b.op(OP_ACCESS_CHAIN, ptr_out_v4, out_per_vert, c_i0), pos)

    b.emit_op(OP_RETURN)
    b.emit_op(OP_FUNCTION_END)
    return b.assemble()


def build_depth_blit_frag_shader() -> list[int]:
    """MSAA texture2DMS depth copy/resolve fragment shader writing gl_FragDepth."""
    b = SpvBuilder()
    b.capability(CAP_SHADER)
    glsl = b.ext_import("GLSL.std.450")
    b.memory_model()

    vt = b.t_void()
    it = b.t_int(1)
    ft = b.t_float()
    v2i = b.t_vec(it, 2)
    v4 = b.t_vec(ft, 4)
    img2dms = b.t_image2d_ms()

    # Push constants: 8 floats (srcOffX, srcOffY, srcScaleX, srcScaleY, maxSrcX, maxSrcY, dstOffX, dstOffY)
    pc_ty = b.t_struct([ft] * 8)
    b.decorate(pc_ty, DEC_BLOCK)
    for idx in range(8):
        b.member_decorate(pc_ty, idx, DEC_OFFSET, idx * 4)
    pc_var = b.g_var(SC_PUSH_CONSTANT, pc_ty)

    u_depth_ms = b.g_var(SC_UNIFORM_CONSTANT, img2dms)
    b.decorate(u_depth_ms, DEC_DESCRIPTOR_SET, 0)
    b.decorate(u_depth_ms, DEC_BINDING, 0)

    in_frag_coord = b.g_var(SC_INPUT, v4)
    b.decorate(in_frag_coord, DEC_BUILTIN, BUILTIN_FRAG_COORD)

    out_frag_depth = b.g_var(SC_OUTPUT, ft)
    b.decorate(out_frag_depth, DEC_BUILTIN, BUILTIN_FRAG_DEPTH)

    main_fn = b.new_id()
    b.entry_point(EXEC_FRAGMENT, main_fn, "main", [in_frag_coord, out_frag_depth])
    b.exec_mode(main_fn, MODE_ORIGIN_UPPER_LEFT)
    b.exec_mode(main_fn, MODE_DEPTH_REPLACING)

    c_i = [b.c_i32(k) for k in range(8)]
    c_f0 = b.c_f32(0.0)
    ptr_pc_f = b.t_ptr(SC_PUSH_CONSTANT, ft)

    fn_ty = b.t_fn(vt, [])
    b.emit_op(OP_FUNCTION, vt, main_fn, 0, fn_ty)
    b.emit_op(OP_LABEL, b.new_id())

    def load_pc(i: int) -> int:
        return b.load(ft, b.op(OP_ACCESS_CHAIN, ptr_pc_f, pc_var, c_i[i]))

    fc = b.load(v4, in_frag_coord)
    fc_x = b.op(OP_COMPOSITE_EXTRACT, ft, fc, 0)
    fc_y = b.op(OP_COMPOSITE_EXTRACT, ft, fc, 1)

    src_x_raw = b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, b.op(OP_F_SUB, ft, fc_x, load_pc(6)), load_pc(2)), load_pc(0))
    src_y_raw = b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, b.op(OP_F_SUB, ft, fc_y, load_pc(7)), load_pc(3)), load_pc(1))
    src_x = b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, src_x_raw), c_f0, load_pc(4))
    src_y = b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, src_y_raw), c_f0, load_pc(5))

    ix = b.op(OP_CONVERT_F_TO_S, it, src_x)
    iy = b.op(OP_CONVERT_F_TO_S, it, src_y)
    coord = b.op(OP_COMPOSITE_CONSTRUCT, v2i, ix, iy)
    loaded_img = b.load(img2dms, u_depth_ms)
    fetched = b.op(OP_IMAGE_FETCH, v4, loaded_img, coord, IMAGE_OPERAND_SAMPLE, c_i[0])
    depth_val = b.op(OP_COMPOSITE_EXTRACT, ft, fetched, 0)
    b.store(out_frag_depth, depth_val)

    b.emit_op(OP_RETURN)
    b.emit_op(OP_FUNCTION_END)
    return b.assemble()


def build_flow_guide_depth_frag_shader(msaa: bool) -> list[int]:
    """Resolve 1x or MSAA D32_SFLOAT depth into perceptual RGBA8 flow guide (R=encZ, B=hasZ, A=1)."""
    b = SpvBuilder()
    b.capability(CAP_SHADER)
    glsl = b.ext_import("GLSL.std.450")
    b.memory_model()

    vt = b.t_void()
    bt = b.t_bool()
    it = b.t_int(1)
    ft = b.t_float()
    v2i = b.t_vec(it, 2)
    v4 = b.t_vec(ft, 4)
    img_ty = b.t_image2d_ms() if msaa else b.t_image2d()

    # Push constants: 8 floats (srcOffX, srcOffY, srcScaleX, srcScaleY, maxSrcX, maxSrcY, dstOffX, dstOffY)
    pc_ty = b.t_struct([ft] * 8)
    b.decorate(pc_ty, DEC_BLOCK)
    for idx in range(8):
        b.member_decorate(pc_ty, idx, DEC_OFFSET, idx * 4)
    pc_var = b.g_var(SC_PUSH_CONSTANT, pc_ty)

    u_depth = b.g_var(SC_UNIFORM_CONSTANT, img_ty)
    b.decorate(u_depth, DEC_DESCRIPTOR_SET, 0)
    b.decorate(u_depth, DEC_BINDING, 0)

    in_frag_coord = b.g_var(SC_INPUT, v4)
    b.decorate(in_frag_coord, DEC_BUILTIN, BUILTIN_FRAG_COORD)

    out_col = b.g_var(SC_OUTPUT, v4)
    b.decorate(out_col, DEC_LOCATION, 0)

    main_fn = b.new_id()
    b.entry_point(EXEC_FRAGMENT, main_fn, "main", [in_frag_coord, out_col])
    b.exec_mode(main_fn, MODE_ORIGIN_UPPER_LEFT)

    c_i = [b.c_i32(k) for k in range(8)]
    c_f0 = b.c_f32(0.0)
    c_f1 = b.c_f32(1.0)
    c_fEps = b.c_f32(1.0e-6)
    c_f64 = b.c_f32(64.0)
    c_f63 = b.c_f32(63.0)
    c_f065 = b.c_f32(0.65)
    c_f035 = b.c_f32(0.35)
    ptr_pc_f = b.t_ptr(SC_PUSH_CONSTANT, ft)

    fn_ty = b.t_fn(vt, [])
    b.emit_op(OP_FUNCTION, vt, main_fn, 0, fn_ty)
    b.emit_op(OP_LABEL, b.new_id())

    def load_pc(i: int) -> int:
        return b.load(ft, b.op(OP_ACCESS_CHAIN, ptr_pc_f, pc_var, c_i[i]))

    fc = b.load(v4, in_frag_coord)
    fc_x = b.op(OP_COMPOSITE_EXTRACT, ft, fc, 0)
    fc_y = b.op(OP_COMPOSITE_EXTRACT, ft, fc, 1)

    src_x_raw = b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, b.op(OP_F_SUB, ft, fc_x, load_pc(6)), load_pc(2)), load_pc(0))
    src_y_raw = b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, b.op(OP_F_SUB, ft, fc_y, load_pc(7)), load_pc(3)), load_pc(1))
    src_x = b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, src_x_raw), c_f0, load_pc(4))
    src_y = b.ext(glsl, ft, GLSL_FCLAMP, b.ext(glsl, ft, GLSL_FLOOR, src_y_raw), c_f0, load_pc(5))

    ix = b.op(OP_CONVERT_F_TO_S, it, src_x)
    iy = b.op(OP_CONVERT_F_TO_S, it, src_y)
    coord = b.op(OP_COMPOSITE_CONSTRUCT, v2i, ix, iy)
    loaded_img = b.load(img_ty, u_depth)
    img_op = IMAGE_OPERAND_SAMPLE if msaa else IMAGE_OPERAND_LOD
    fetched = b.op(OP_IMAGE_FETCH, v4, loaded_img, coord, img_op, c_i[0])
    z_raw = b.op(OP_COMPOSITE_EXTRACT, ft, fetched, 0)
    z_clamped = b.ext(glsl, ft, GLSL_FCLAMP, z_raw, c_f0, c_f1)

    # Hybrid perceptual depth curve: 0.65 * (64*z / (1 + 63*z)) + 0.35 * z
    # Preserves crisp 8-bit separation across both hyperbolic far 3D Z and near-plane Z.
    hyp_num = b.op(OP_F_MUL, ft, c_f64, z_clamped)
    hyp_den = b.op(OP_F_ADD, ft, c_f1, b.op(OP_F_MUL, ft, c_f63, z_clamped))
    enc_hyp = b.op(OP_F_DIV, ft, hyp_num, hyp_den)
    enc_z = b.ext(glsl, ft, GLSL_FCLAMP,
                  b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, c_f065, enc_hyp), b.op(OP_F_MUL, ft, c_f035, z_clamped)),
                  c_f0, c_f1)
    has_z = b.op(OP_SELECT, ft, b.op(OP_F_ORD_GREATER_THAN, bt, z_clamped, c_fEps), c_f1, c_f0)
    out_v4 = b.op(OP_COMPOSITE_CONSTRUCT, v4, enc_z, c_f0, has_z, c_f1)
    b.store(out_col, out_v4)

    b.emit_op(OP_RETURN)
    b.emit_op(OP_FUNCTION_END)
    return b.assemble()


def build_flow_guide_hud_frag_shader() -> list[int]:
    """Hardware 2D-HUD mask fragment shader sharing kGsVertSpv + VkGsPushConstants + binding 0 u_tex."""
    b = SpvBuilder()
    b.capability(CAP_SHADER)
    glsl = b.ext_import("GLSL.std.450")
    b.memory_model()

    bt = b.t_bool()
    ft = b.t_float()
    ut = b.t_int(0)
    it = b.t_int(1)
    v2 = b.t_vec(ft, 2)
    v3 = b.t_vec(ft, 3)
    v4 = b.t_vec(ft, 4)
    s2d = b.t_sampled_image2d()

    pc_var, _, _, _ = declare_push_constants(b)
    u_tex = b.g_var(SC_UNIFORM_CONSTANT, s2d)
    b.decorate(u_tex, DEC_DESCRIPTOR_SET, 0)
    b.decorate(u_tex, DEC_BINDING, 0)

    in_col = b.g_var(SC_INPUT, v4)
    in_stq = b.g_var(SC_INPUT, v3)
    b.decorate(in_col, DEC_LOCATION, 0)
    b.decorate(in_col, DEC_CENTROID)
    b.decorate(in_stq, DEC_LOCATION, 1)
    b.decorate(in_stq, DEC_CENTROID)

    out_col = b.g_var(SC_OUTPUT, v4)
    b.decorate(out_col, DEC_LOCATION, 0)

    main_fn = b.new_id()
    b.entry_point(EXEC_FRAGMENT, main_fn, "main", [in_col, in_stq, out_col])
    b.exec_mode(main_fn, MODE_ORIGIN_UPPER_LEFT)

    c_i2 = b.c_i32(2)
    c_i3 = b.c_i32(3)
    c_i8 = b.c_i32(8)
    c_i9 = b.c_i32(9)
    c_i10 = b.c_i32(10)
    c_i11 = b.c_i32(11)
    c_i12 = b.c_i32(12)

    c_u0 = b.c_u32(0)
    c_u1 = b.c_u32(1)
    c_u2 = b.c_u32(2)
    c_u3 = b.c_u32(3)
    c_u4 = b.c_u32(4)
    c_u6 = b.c_u32(6)
    c_u7 = b.c_u32(7)
    c_u8 = b.c_u32(8)
    c_u16 = b.c_u32(16)
    c_u22 = b.c_u32(22)
    c_u28 = b.c_u32(28)
    c_uFF = b.c_u32(0xFF)
    c_uFFF = b.c_u32(0xFFF)
    c_uFFFF = b.c_u32(0xFFFF)

    c_flag_tme = b.c_u32(1 << 0)
    c_flag_fst = b.c_u32(1 << 1)
    c_flag_tcc = b.c_u32(1 << 2)
    c_flag_ate = b.c_u32(1 << 6)
    c_flag_tex24 = b.c_u32(1 << 11)
    c_flag_texa_aem = b.c_u32(1 << 12)
    c_flag_clamp_edge_u = b.c_u32(1 << 25)
    c_flag_clamp_edge_v = b.c_u32(1 << 26)
    c_uRegMask = b.c_u32(0xA)

    c_f0 = b.c_f32(0.0)
    c_f05 = b.c_f32(0.5)
    c_f1 = b.c_f32(1.0)
    c_fOneMinusEps = b.c_f32(1.0 - 1.0e-5)
    c_fEps = b.c_f32(1.0e-20)
    c_fRgbEps = b.c_f32(0.5 / 255.0)
    c_f255 = b.c_f32(255.0)
    c_f255_128 = b.c_f32(255.0 / 128.0)
    c_fMinBlendAlpha = b.c_f32(4.0 / 255.0)
    c_v4Hud = b.c_vec(v4, [c_f0, c_f1, c_f0, c_f1])

    p_fn_f = b.t_ptr(SC_FUNCTION, ft)

    fn_ty = b.t_fn(b.t_void(), [])
    b.emit_op(OP_FUNCTION, b.t_void(), main_fn, 0, fn_ty)
    b.emit_op(OP_LABEL, b.new_id())

    alpha_var = b.op(OP_VARIABLE, p_fn_f, SC_FUNCTION)
    v_col = b.load(v4, in_col)
    b.store(alpha_var, b.op(OP_COMPOSITE_EXTRACT, ft, v_col, 3))

    flags = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i8))
    uv_sx = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i2))
    uv_sy = b.load(ft, b.access(pc_var, ft, SC_PUSH_CONSTANT, c_i3))

    def has_flag(mask_id: int) -> int:
        return b.op(OP_I_NOT_EQUAL, bt, b.op(OP_BITWISE_AND, ut, flags, mask_id), c_u0)

    # 1. Texture fetch & alpha combine
    tme_lbl = b.new_id()
    tme_merge = b.new_id()
    tme_cond = has_flag(c_flag_tme)
    b.emit_op(OP_SELECTION_MERGE, tme_merge, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, tme_cond, tme_lbl, tme_merge)
    b.emit_op(OP_LABEL, tme_lbl)

    stq = b.load(v3, in_stq)
    st = b.op(OP_VECTOR_SHUFFLE, v2, stq, stq, 0, 1)
    qv = b.op(OP_COMPOSITE_EXTRACT, ft, stq, 2)
    q_abs = b.ext(glsl, ft, GLSL_FABS, qv)
    safe_q = b.op(OP_SELECT, ft, b.op(OP_F_ORD_GREATER_THAN, bt, q_abs, c_fEps), qv, c_f1)
    uv_stq = b.op(OP_VECTOR_TIMES_SCALAR, v2, st, b.op(OP_F_DIV, ft, c_f1, safe_q))
    is_fst = has_flag(c_flag_fst)
    ux = b.op(OP_SELECT, ft, is_fst, b.op(OP_COMPOSITE_EXTRACT, ft, st, 0), b.op(OP_COMPOSITE_EXTRACT, ft, uv_stq, 0))
    vy = b.op(OP_SELECT, ft, is_fst, b.op(OP_COMPOSITE_EXTRACT, ft, st, 1), b.op(OP_COMPOSITE_EXTRACT, ft, uv_stq, 1))
    uv = b.op(OP_COMPOSITE_CONSTRUCT, v2, b.op(OP_F_MUL, ft, ux, uv_sx), b.op(OP_F_MUL, ft, vy, uv_sy))

    tsf = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i9))
    has_region = b.op(OP_I_NOT_EQUAL, bt, b.op(OP_BITWISE_AND, ut, tsf, c_uRegMask), c_u0)
    uv_x = b.op(OP_COMPOSITE_EXTRACT, ft, uv, 0)
    uv_y = b.op(OP_COMPOSITE_EXTRACT, ft, uv, 1)
    tw_u = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u4), c_uFFF))
    th_u = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u16), c_uFFF))
    t_scale_y_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u28))
    t_scale_y = b.ext(glsl, ft, GLSL_FMAX, t_scale_y_raw, c_f1)
    t_scale_x_u = b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u28)
    has_scale_x = b.op(OP_I_NOT_EQUAL, bt, t_scale_x_u, c_u0)
    t_scale_x = b.op(OP_SELECT, ft, has_scale_x, b.op(OP_CONVERT_U_TO_F, ft, t_scale_x_u), t_scale_y)
    half_phys_u = b.op(OP_F_DIV, ft, c_f05, t_scale_x)
    half_phys_v = b.op(OP_F_DIV, ft, c_f05, t_scale_y)
    wrap_u = b.op(OP_BITWISE_AND, ut, tsf, c_u3)
    wrap_v = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, tsf, c_u2), c_u3)
    cmm_u = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i10))
    cmm_v = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i11))
    min_u_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, cmm_u, c_uFFFF))
    max_u_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_u, c_u16))
    min_v_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_BITWISE_AND, ut, cmm_v, c_uFFFF))
    max_v_raw = b.op(OP_CONVERT_U_TO_F, ft, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_v, c_u16))
    min_u_f = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, min_u_raw, half_phys_u), tw_u)
    max_u_f0 = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, max_u_raw, c_f1), half_phys_u), tw_u)
    max_u_f = b.ext(glsl, ft, GLSL_FMAX, max_u_f0, min_u_f)
    min_v_f = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, min_v_raw, half_phys_v), th_u)
    max_v_f0 = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, max_v_raw, c_f1), half_phys_v), th_u)
    max_v_f = b.ext(glsl, ft, GLSL_FMAX, max_v_f0, min_v_f)
    clamped_ux = b.ext(glsl, ft, GLSL_FCLAMP, uv_x, min_u_f, max_u_f)
    clamped_vy = b.ext(glsl, ft, GLSL_FCLAMP, uv_y, min_v_f, max_v_f)
    u_px = b.op(OP_F_MUL, ft, uv_x, tw_u)
    v_px = b.op(OP_F_MUL, ft, uv_y, th_u)
    u_floor = b.ext(glsl, ft, GLSL_FLOOR, u_px)
    v_floor = b.ext(glsl, ft, GLSL_FLOOR, v_px)
    u_frac = b.ext(glsl, ft, GLSL_FCLAMP, b.op(OP_F_SUB, ft, u_px, u_floor), c_f0, c_fOneMinusEps)
    v_frac = b.ext(glsl, ft, GLSL_FCLAMP, b.op(OP_F_SUB, ft, v_px, v_floor), c_f0, c_fOneMinusEps)
    ux_px_i = b.op(OP_BITCAST, ut, b.op(OP_CONVERT_F_TO_S, it, u_floor))
    vy_px_i = b.op(OP_BITCAST, ut, b.op(OP_CONVERT_F_TO_S, it, v_floor))
    rr_ux_i = b.op(OP_BITWISE_OR, ut, b.op(OP_BITWISE_AND, ut, ux_px_i, b.op(OP_BITWISE_AND, ut, cmm_u, c_uFFFF)), b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_u, c_u16))
    rr_vy_i = b.op(OP_BITWISE_OR, ut, b.op(OP_BITWISE_AND, ut, vy_px_i, b.op(OP_BITWISE_AND, ut, cmm_v, c_uFFFF)), b.op(OP_SHIFT_RIGHT_LOGICAL, ut, cmm_v, c_u16))
    rr_ux_f_raw = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, b.op(OP_CONVERT_U_TO_F, ft, rr_ux_i), u_frac), tw_u)
    rr_vy_f_raw = b.op(OP_F_DIV, ft, b.op(OP_F_ADD, ft, b.op(OP_CONVERT_U_TO_F, ft, rr_vy_i), v_frac), th_u)
    edge_max_u = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, min_u_raw, c_f1), half_phys_u), tw_u)
    edge_max_v = b.op(OP_F_DIV, ft, b.op(OP_F_SUB, ft, b.op(OP_F_ADD, ft, min_v_raw, c_f1), half_phys_v), th_u)
    rr_ux_f = b.op(OP_SELECT, ft, has_flag(c_flag_clamp_edge_u), b.ext(glsl, ft, GLSL_FMIN, rr_ux_f_raw, edge_max_u), rr_ux_f_raw)
    rr_vy_f = b.op(OP_SELECT, ft, has_flag(c_flag_clamp_edge_v), b.ext(glsl, ft, GLSL_FMIN, rr_vy_f_raw, edge_max_v), rr_vy_f_raw)
    is_rc_u = b.op(OP_I_EQUAL, bt, wrap_u, c_u2)
    is_rc_v = b.op(OP_I_EQUAL, bt, wrap_v, c_u2)
    is_rr_u = b.op(OP_I_EQUAL, bt, wrap_u, c_u3)
    is_rr_v = b.op(OP_I_EQUAL, bt, wrap_v, c_u3)
    uv_x = b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rr_u), rr_ux_f, b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rc_u), clamped_ux, uv_x))
    uv_y = b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rr_v), rr_vy_f, b.op(OP_SELECT, ft, b.op(OP_LOGICAL_AND, bt, has_region, is_rc_v), clamped_vy, uv_y))
    uv_final = b.op(OP_COMPOSITE_CONSTRUCT, v2, uv_x, uv_y)

    tex_col = b.op(OP_IMAGE_SAMPLE_IMPLICIT_LOD, v4, b.load(s2d, u_tex), uv_final)
    cur_a = b.load(ft, alpha_var)
    tex_a_raw = b.op(OP_COMPOSITE_EXTRACT, ft, tex_col, 3)

    ta0_u = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u16), c_uFF)
    ta0_f = b.op(OP_F_DIV, ft, b.op(OP_CONVERT_U_TO_F, ft, ta0_u), c_f255)
    r_z = b.op(OP_F_ORD_LESS_THAN, bt, b.op(OP_COMPOSITE_EXTRACT, ft, tex_col, 0), c_fRgbEps)
    g_z = b.op(OP_F_ORD_LESS_THAN, bt, b.op(OP_COMPOSITE_EXTRACT, ft, tex_col, 1), c_fRgbEps)
    b_z = b.op(OP_F_ORD_LESS_THAN, bt, b.op(OP_COMPOSITE_EXTRACT, ft, tex_col, 2), c_fRgbEps)
    rgb_z = b.op(OP_LOGICAL_AND, bt, b.op(OP_LOGICAL_AND, bt, r_z, g_z), b_z)
    aem_zero = b.op(OP_LOGICAL_AND, bt, has_flag(c_flag_texa_aem), rgb_z)
    tex24_a = b.op(OP_SELECT, ft, aem_zero, c_f0, ta0_f)
    tex_a = b.op(OP_SELECT, ft, has_flag(c_flag_tex24), tex24_a, tex_a_raw)

    tfx = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, flags, c_u3), c_u3)
    is_decal = b.op(OP_I_EQUAL, bt, tfx, c_u1)
    is_hi = b.op(OP_U_GREATER_THAN_EQUAL, bt, tfx, c_u2)
    is_hi1 = b.op(OP_I_EQUAL, bt, tfx, c_u2)
    tcc = has_flag(c_flag_tcc)

    mod_a = b.ext(glsl, ft, GLSL_FMIN, b.op(OP_F_MUL, ft, b.op(OP_F_MUL, ft, cur_a, tex_a), c_f255_128), c_f1)
    hi1_a = b.ext(glsl, ft, GLSL_FMIN, b.op(OP_F_ADD, ft, cur_a, tex_a), c_f1)
    dec_or_mod_a = b.op(OP_SELECT, ft, is_decal, tex_a, mod_a)
    tcc_a = b.op(OP_SELECT, ft, is_hi, b.op(OP_SELECT, ft, is_hi1, hi1_a, tex_a), dec_or_mod_a)
    res_a = b.op(OP_SELECT, ft, tcc, tcc_a, cur_a)
    b.store(alpha_var, res_a)

    b.emit_op(OP_BRANCH, tme_merge)
    b.emit_op(OP_LABEL, tme_merge)

    # 2. Alpha test (ate)
    ate_p = b.load(ut, b.access(pc_var, ut, SC_PUSH_CONSTANT, c_i12))
    ate_lbl = b.new_id()
    ate_merge = b.new_id()
    ate_cond = has_flag(c_flag_ate)
    b.emit_op(OP_SELECTION_MERGE, ate_merge, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, ate_cond, ate_lbl, ate_merge)
    b.emit_op(OP_LABEL, ate_lbl)

    atst = b.op(OP_BITWISE_AND, ut, ate_p, c_u7)
    aref_u = b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p, c_u8), c_uFF)
    aref_f = b.op(OP_CONVERT_U_TO_F, ft, aref_u)
    a_cur = b.load(ft, alpha_var)
    a255 = b.ext(glsl, ft, GLSL_FLOOR, b.op(OP_F_ADD, ft, b.op(OP_F_MUL, ft, a_cur, c_f255), c_f05))

    p0 = b.op(OP_I_EQUAL, bt, c_u0, c_u1)
    p1 = b.op(OP_I_EQUAL, bt, c_u0, c_u0)
    p2 = b.op(OP_F_ORD_LESS_THAN, bt, a255, aref_f)
    p3 = b.op(OP_F_ORD_LESS_THAN_EQUAL, bt, a255, aref_f)
    p4 = b.op(OP_F_ORD_LESS_THAN, bt, b.ext(glsl, ft, GLSL_FABS, b.op(OP_F_SUB, ft, a255, aref_f)), c_f05)
    p5 = b.op(OP_F_ORD_GREATER_THAN_EQUAL, bt, a255, aref_f)
    p6 = b.op(OP_F_ORD_GREATER_THAN, bt, a255, aref_f)
    p7 = b.op(OP_LOGICAL_NOT, bt, p4)

    p01 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u0), p0, p1)
    p23 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u2), p2, p3)
    p45 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u4), p4, p5)
    p67 = b.op(OP_SELECT, bt, b.op(OP_I_EQUAL, bt, atst, c_u6), p6, p7)
    p03 = b.op(OP_SELECT, bt, b.op(OP_U_LESS_THAN, bt, atst, c_u2), p01, p23)
    p47 = b.op(OP_SELECT, bt, b.op(OP_U_LESS_THAN, bt, atst, c_u6), p45, p67)
    ate_pass = b.op(OP_SELECT, bt, b.op(OP_U_LESS_THAN, bt, atst, c_u4), p03, p47)

    kill_lbl = b.new_id()
    keep_lbl = b.new_id()
    b.emit_op(OP_SELECTION_MERGE, keep_lbl, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, ate_pass, keep_lbl, kill_lbl)
    b.emit_op(OP_LABEL, kill_lbl)
    b.emit_op(OP_KILL)
    b.emit_op(OP_LABEL, keep_lbl)

    b.emit_op(OP_BRANCH, ate_merge)
    b.emit_op(OP_LABEL, ate_merge)

    # 3. Transparent cutout rejection for alpha-blended 2D HUD sprites/glyphs (keep opaque !abe draws)
    has_abe = b.op(OP_I_NOT_EQUAL, bt, b.op(OP_BITWISE_AND, ut, b.op(OP_SHIFT_RIGHT_LOGICAL, ut, ate_p, c_u22), c_u1), c_u0)
    a_fin = b.load(ft, alpha_var)
    trans_cutout = b.op(OP_LOGICAL_AND, bt, has_abe, b.op(OP_F_ORD_LESS_THAN, bt, a_fin, c_fMinBlendAlpha))
    kill2_lbl = b.new_id()
    keep2_lbl = b.new_id()
    b.emit_op(OP_SELECTION_MERGE, keep2_lbl, 0)
    b.emit_op(OP_BRANCH_CONDITIONAL, trans_cutout, kill2_lbl, keep2_lbl)
    b.emit_op(OP_LABEL, kill2_lbl)
    b.emit_op(OP_KILL)
    b.emit_op(OP_LABEL, keep2_lbl)

    b.store(out_col, c_v4Hud)
    b.emit_op(OP_RETURN)
    b.emit_op(OP_FUNCTION_END)
    return b.assemble()


def format_spv_array(name: str, words: list[int]) -> str:
    lines = [f"static constexpr uint32_t {name}[] = {{"]
    for i in range(0, len(words), 8):
        chunk = ", ".join(f"0x{w:08X}u" for w in words[i : i + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main() -> None:
    vert = build_vert_shader()
    frag = build_frag_shader()
    depth_vert = build_depth_blit_vert_shader()
    depth_frag = build_depth_blit_frag_shader()
    guide_depth_1x_frag = build_flow_guide_depth_frag_shader(False)
    guide_depth_ms_frag = build_flow_guide_depth_frag_shader(True)
    guide_hud_frag = build_flow_guide_hud_frag_shader()
    out_path = pathlib.Path(__file__).resolve().parents[2] / "extern" / "PS2Recomp" / "ps2xRuntime" / "src" / "lib" / "gs" / "gs_vulkan_shaders.h"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    header = (
        "#pragma once\n"
        "// Auto-generated by tools/scripts/gen_gs_vulkan_shaders.py - DO NOT EDIT BY HAND\n"
        "#include <cstdint>\n\n"
        + format_spv_array("kGsVertSpv", vert)
        + "\n\n"
        + format_spv_array("kGsFragSpv", frag)
        + "\n\n"
        + format_spv_array("kDepthBlitVertSpv", depth_vert)
        + "\n\n"
        + format_spv_array("kDepthBlitFragSpv", depth_frag)
        + "\n\n"
        + format_spv_array("kFlowGuideDepth1xFragSpv", guide_depth_1x_frag)
        + "\n\n"
        + format_spv_array("kFlowGuideDepthMsFragSpv", guide_depth_ms_frag)
        + "\n\n"
        + format_spv_array("kFlowGuideHudFragSpv", guide_hud_frag)
        + "\n"
    )
    out_path.write_text(header, encoding="utf-8", newline="\n")
    print(
        f"Generated {out_path} (vert={len(vert)} words, frag={len(frag)} words, "
        f"depthVert={len(depth_vert)} words, depthFrag={len(depth_frag)} words, "
        f"guideDepth1x={len(guide_depth_1x_frag)} words, guideDepthMs={len(guide_depth_ms_frag)} words, "
        f"guideHud={len(guide_hud_frag)} words)"
    )


if __name__ == "__main__":
    main()
