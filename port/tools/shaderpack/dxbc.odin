package main

// shaderpack --dxbc: the shader pack for Direct3D 11. The version 4 pack's layout (dxil.odin: the same translation,
// tables, keys and helpers) with module format 'DXBC': the HLSL of the Direct3D 12 pack rewritten for shader model
// 5.0 (dxbc_sm5) and compiled by d3dcompiler_47.dll's D3DCompile (dxbc_compile_windows.odin; Windows only, as the
// renderer). The Direct3D 11 device (port/sdk/d3d/d3d11_backend.cpp) binds what each module's reflection (RDEF) names:
//   - textures and samplers compacted per module in their order of declaration, t0.. / s0.. (shader model 5.0 has 128
//     SRV slots but 16 samplers and no register spaces); the device maps each back to its slot of the universal layout
//     by name: xe_tf<fetch>_<2d|3d|cube|stacked> (t 0 / 32 / 64 / 96 + fetch) and xe_tf<fetch>_sampler<v> (s 128 +
//     32 v + fetch);
//   - Direct3D 11 views cannot swizzle: every fetch result goes through xe_swizzle(value, slot) with the slot's
//     swizzle from cbuffer XeSwizzle b6 (the device's, per stage: e_gpu_swizzle bytes, 0x06050403 the identity);
//   - the vertex streams t32-t47 (xe_stream_load: shader model 5.0 indexes resource arrays by literals only), the
//     memexport buffers u4-u7 (above the four render targets a pixel shader may write), the constant blocks b0-b5;
//   - fxc's limits: a negation statement as a sign flip (fxc folds `-x` into a select's source as a negate modifier,
//     which shader model 5.0 does not allow there: an internal compiler error), the dispatcher's `continue` out of a
//     switch as `break` + xe_pc (no continue in a switch), HLSL 2021's select / or as macros.

import "core:fmt"
import "core:hash/xxhash"
import "core:os"
import "core:strings"

DXBC_FORMAT :: 0x43425844 // "DXBC" little-endian (shader_pack.h SHADER_PACK_MODULE_FORMAT_DXBC)
DXBC_STREAM_BASE :: 32
DXBC_MAX_TEXTURES :: 32 // XeSwizzle's slots
DXBC_MAX_SAMPLERS :: 16

DXBC_PRELUDE :: `#pragma warning(disable : 3557 3577 3595 4008 4714)
#define select(c, a, b) ((c) ? (a) : (b))
#define or(a, b) ((a) || (b))
cbuffer XeSwizzle : register(b6) {
	uint4 xe_swizzles[8];
};
float xe_swizzle_pick(float4 v, uint c) {
	return c == 3u ? v.x : (c == 4u ? v.y : (c == 5u ? v.z : (c == 6u ? v.w : (c == 2u ? 1.0 : 0.0))));
}
float4 xe_swizzle(float4 v, uint slot) {
	uint code = xe_swizzles[slot >> 2u][slot & 3u];
	float4 r = v;
	[branch] if (code != 0x06050403u) {
		r = float4(xe_swizzle_pick(v, code & 0xFFu), xe_swizzle_pick(v, (code >> 8u) & 0xFFu),
			xe_swizzle_pick(v, (code >> 16u) & 0xFFu), xe_swizzle_pick(v, code >> 24u));
	}
	return r;
}
`

@(private = "file")
indent_of :: proc(l: string) -> string {
	i := 0
	for i < len(l) && (l[i] == '\t' || l[i] == ' ') {i += 1}
	return l[:i]
}

@(private = "file")
is_ident_char :: proc(c: u8) -> bool {return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'}

// `t<digits>` with an optional .xyzw swizzle: the whole of s
@(private = "file")
is_temp :: proc(s: string) -> bool {
	if len(s) < 2 || s[0] != 't' {return false}
	i := 1
	for i < len(s) && s[i] >= '0' && s[i] <= '9' {i += 1}
	if i == 1 {return false}
	if i == len(s) {return true}
	if s[i] != '.' || i + 1 == len(s) {return false}
	for c in s[i + 1:] {if c != 'x' && c != 'y' && c != 'z' && c != 'w' {return false}}
	return true
}

// The Direct3D 12 module text in shader model 5.0 form (see the top); err when it cannot be (more textures or samplers
// than the device binds).
dxbc_sm5 :: proc(text: string, allocator := context.allocator) -> (out: string, err: string) {
	context.allocator = allocator
	lines := strings.split(text, "\n", context.temp_allocator)
	res := make([dynamic]string, 0, len(lines) + 64, context.temp_allocator)
	tex := make(map[string]int, 16, context.temp_allocator)
	nsmp := 0
	for line_in in lines {
		line := line_in
		trimmed := strings.trim_space(line)
		if strings.has_prefix(line, "#define XE_ROOT_SIGNATURE") || trimmed == "[RootSignature(XE_ROOT_SIGNATURE)]" {continue}
		if strings.contains(line, ", space0)") {
			line, _ = strings.replace_all(line, ", space0)", ")", context.temp_allocator)
		}
		// declarations
		if (strings.has_prefix(line, "Texture2D<float4> ") || strings.has_prefix(line, "Texture3D<float4> ") ||
			   strings.has_prefix(line, "TextureCube<float4> ") || strings.has_prefix(line, "Texture2DArray<float4> ")) &&
		   strings.has_suffix(line, ", space1);") {
			sp := strings.index_byte(line, ' ')
			rest := line[sp + 1:]
			name := rest[:strings.index_byte(rest, ' ')]
			slot := len(tex)
			if slot >= DXBC_MAX_TEXTURES {return "", fmt.tprintf("more than %d textures", DXBC_MAX_TEXTURES)}
			tex[name] = slot
			line = fmt.tprintf("%s %s : register(t%d);", line[:sp], name, slot)
		} else if strings.has_prefix(line, "SamplerState ") && strings.has_suffix(line, ", space1);") {
			rest := line[len("SamplerState "):]
			name := rest[:strings.index_byte(rest, ' ')]
			if nsmp >= DXBC_MAX_SAMPLERS {return "", fmt.tprintf("more than %d samplers", DXBC_MAX_SAMPLERS)}
			line = fmt.tprintf("SamplerState %s : register(s%d);", name, nsmp)
			nsmp += 1
		} else if line == "ByteAddressBuffer xe_vertex_streams[16] : register(t0, space2);" {
			sb := strings.builder_make(context.temp_allocator)
			for s in 0 ..< 16 {fmt.sbprintf(&sb, "ByteAddressBuffer xe_vertex_stream%d : register(t%d);\n", s, DXBC_STREAM_BASE + s)}
			strings.write_string(&sb, "uint xe_stream_load(uint s, uint a) {\n\t[branch] switch (s) {\n")
			for s in 0 ..< 15 {fmt.sbprintf(&sb, "\tcase %du: return xe_vertex_stream%d.Load(a);\n", s, s)}
			strings.write_string(&sb, "\tdefault: return xe_vertex_stream15.Load(a);\n\t}\n}")
			line = strings.to_string(sb)
		} else if line == "RWByteAddressBuffer xe_memexport_buffers[4] : register(u0, space2);" {
			line = "RWByteAddressBuffer xe_memexport_buffers[4] : register(u4);"
		}
		// vertex stream loads: xe_vertex_streams[X].Load( -> xe_stream_load(X,
		for {
			k := strings.index(line, "xe_vertex_streams[")
			if k < 0 {break}
			start := k + len("xe_vertex_streams[")
			close := strings.index_byte(line[start:], ']')
			if close < 0 || !strings.has_prefix(line[start + close:], "].Load(") {return "", "a vertex stream access of another form"}
			line = fmt.tprintf("%sxe_stream_load(%s, %s", line[:k], line[start:start + close], line[start + close + len("].Load("):])
		}
		ind := indent_of(line)
		body := line[len(ind):]
		// `T tN = -(E);` / `T tN = -tM;` -> a sign flip (no negate modifier for fxc to misplace)
		if strings.has_prefix(body, "float") && strings.has_suffix(body, ");") || strings.has_prefix(body, "float") && strings.has_suffix(body, ";") {
			eq := strings.index(body, " = -")
			if eq > 0 {
				decl := body[:eq]
				rhs := body[eq + len(" = -"):len(body) - 1]
				operand := ""
				if strings.has_prefix(rhs, "(") && strings.has_suffix(rhs, ")") {
					inner := rhs[1:len(rhs) - 1]
					depth := 0
					balanced := true
					for c in inner {
						if c == '(' {depth += 1}
						if c == ')' {depth -= 1; if depth < 0 {balanced = false}}
					}
					if balanced && depth == 0 {operand = inner}
				} else if is_temp(rhs) {
					operand = rhs
				}
				parts := strings.split(decl, " ", context.temp_allocator)
				if operand != "" && len(parts) == 2 && is_temp(parts[1]) {
					line = fmt.tprintf("%s%s = asfloat(asuint(%s) ^ 0x80000000u);", ind, decl, operand)
					body = line[len(ind):]
				}
			}
		}
		// `float4 tN = xe_tfF_K.SampleX(...);` -> through the slot's swizzle
		if strings.has_prefix(body, "float4 t") && strings.has_suffix(body, ");") {
			eq := strings.index(body, " = xe_tf")
			if eq > 0 {
				rhs := body[eq + 3:len(body) - 1]
				dot := strings.index(rhs, ".Sample")
				if dot > 0 {
					if slot, ok := tex[rhs[:dot]]; ok {
						line = fmt.tprintf("%s%s = xe_swizzle(%s, %du);", ind, body[:eq], rhs, slot)
					}
				}
			}
		}
		append(&res, line)
	}
	// the dispatcher: no continue in a switch
	for i := 0; i < len(res); i += 1 {
		if strings.trim_space(res[i]) != "switch (xe_pc) {" {continue}
		ind := indent_of(res[i])
		close := strings.concatenate({ind, "}"}, context.temp_allocator)
		j := i + 1
		for j < len(res) && res[j] != close {
			st := strings.trim_space(res[j])
			pre := indent_of(res[j])
			if st == "continue;" {res[j] = strings.concatenate({pre, "break;"}, context.temp_allocator)}
			else if st == "break;" {res[j] = strings.concatenate({pre, "xe_pc = -1; break;"}, context.temp_allocator)}
			j += 1
		}
		if j + 1 >= len(res) || res[j + 1] != strings.concatenate({ind, "break;"}, context.temp_allocator) {
			return "", "the dispatcher has another form"
		}
		res[j + 1] = strings.concatenate({ind, "if (xe_pc < 0) break;"}, context.temp_allocator)
		break
	}
	sb := strings.builder_make(allocator)
	strings.write_string(&sb, DXBC_PRELUDE)
	for l, i in res {
		strings.write_string(&sb, l)
		if i + 1 < len(res) {strings.write_byte(&sb, '\n')}
	}
	return strings.to_string(sb), ""
}

// A DXIL profile (vs_6_0) as its shader model 5.0 one (vs_5_0).
dxbc_profile :: proc(profile: string) -> string {
	if strings.has_suffix(profile, "_6_0") {return fmt.aprintf("%s_5_0", profile[:len(profile) - 4])}
	return profile
}

// The DXBC container of a shader model 5.0 module: magic, size, a shader part (SHDR / SHEX) and its reflection (RDEF:
// the Direct3D 11 device binds by it).
dxbc_check_container :: proc(code: []u8) -> string {
	c := code
	if len(c) < 32 || string(c[0:4]) != "DXBC" {return "not a DXBC container"}
	le32 :: proc(b: []u8, o: int) -> u32 {return u32(b[o]) | u32(b[o + 1]) << 8 | u32(b[o + 2]) << 16 | u32(b[o + 3]) << 24}
	if int(le32(c, 24)) != len(c) {return "container size mismatch"}
	n := int(le32(c, 28))
	if 32 + 4 * n > len(c) {return "bad part table"}
	shader, rdef := false, false
	for k in 0 ..< n {
		o := int(le32(c, 32 + 4 * k))
		if o + 8 > len(c) {return "bad part offset"}
		switch string(c[o:o + 4]) {
		case "SHDR", "SHEX": shader = true
		case "RDEF": rdef = true
		}
	}
	if !shader {return "no shader part"}
	if !rdef {return "no reflection part"}
	return ""
}

// One module of the pool (dxil_compile_module for --dxbc): the text in shader model 5.0 form, compiled by D3DCompile,
// cached by the compiler, its flags, the profile and the text (as --dxil caches by DXC's version).
dxbc_compile_module :: proc(pool: ^Dxil_Compile_Pool, i: int) {
	m := &pool.modules[i]
	text, cerr := dxbc_sm5(m.text, context.temp_allocator)
	if cerr != "" {
		m.error = fmt.aprintf("shader model 5.0: %s", cerr)
		return
	}
	profile := dxbc_profile(m.profile)
	key_text := fmt.tprintf("%s\x00%08x\x00%s\x00%s\x00%s", pool.dxc_version, u32(DXBC_COMPILE_FLAGS), profile, m.entry, text)
	h := xxhash.XXH3_128(transmute([]u8)key_text)
	cache_path := fmt.tprintf("%s/cache/%016x%016x.dxbc", pool.work, u64(h >> 64), u64(h))
	src := fmt.tprintf("%s/hlsl/%d.hlsl", pool.work, i)
	out := fmt.tprintf("%s/dxil/%d.dxbc", pool.work, i)
	_ = write_file(src, text)
	if !opts.rebuild {
		if data, err := os.read_entire_file(cache_path, context.allocator); err == nil {
			m.code = data
			m.cached = true
			return
		}
	}
	code, err := dxbc_compile(text, profile, m.entry, src, context.allocator)
	if err != "" {
		m.error = err
		return
	}
	m.code = code
	_ = os.write_entire_file(out, code)
	_ = os.write_entire_file(cache_path, code)
}
