#+build windows
package main

// dxbc_compile for Windows hosts (dxbc.odin): D3DCompile of d3dcompiler_47.dll (the fxc compiler; in System32 from
// Windows 8.1, else beside shaderpack.exe), opened once. D3DCompile is safe to call from several threads.

import "core:dynlib"
import "core:fmt"
import "core:strings"
import "core:sync"

@(private = "file")
ID3DBlob_Vtbl :: struct {
	QueryInterface:   proc "system" (this: rawptr, riid: rawptr, out: ^rawptr) -> i32,
	AddRef:           proc "system" (this: rawptr) -> u32,
	Release:          proc "system" (this: rawptr) -> u32,
	GetBufferPointer: proc "system" (this: rawptr) -> rawptr,
	GetBufferSize:    proc "system" (this: rawptr) -> uint,
}

@(private = "file")
ID3DBlob :: struct {
	vtbl: ^ID3DBlob_Vtbl,
}

@(private = "file")
D3DCompile_Proc :: proc "system" (src: rawptr, size: uint, name: cstring, defines: rawptr, include: rawptr, entry: cstring, target: cstring, flags1: u32, flags2: u32, code: ^^ID3DBlob, errors: ^^ID3DBlob) -> i32

@(private = "file")
dxbc_state: struct {
	once:    sync.Once,
	compile: D3DCompile_Proc,
	error:   string,
}

D3DCOMPILE_IEEE_STRICTNESS :: 1 << 13
D3DCOMPILE_OPTIMIZATION_LEVEL3 :: 1 << 15
D3DCOMPILE_WARNINGS_ARE_ERRORS :: 1 << 18
DXBC_COMPILE_FLAGS :: D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS

@(private = "file")
dxbc_open :: proc() {
	lib, ok := dynlib.load_library("d3dcompiler_47.dll")
	if !ok {
		dxbc_state.error = "d3dcompiler_47.dll is not installed (it ships with Windows 8.1 and later; put it beside shaderpack.exe)"
		return
	}
	sym, found := dynlib.symbol_address(lib, "D3DCompile")
	if !found {
		dxbc_state.error = "d3dcompiler_47.dll has no D3DCompile"
		return
	}
	dxbc_state.compile = cast(D3DCompile_Proc)sym
}

// "" when the compiler can be used, else why not.
dxbc_compiler_error :: proc() -> string {
	sync.once_do(&dxbc_state.once, dxbc_open)
	return dxbc_state.error
}

// Compiles one module: its DXBC container, or the compiler's diagnostics.
dxbc_compile :: proc(text, profile, entry, name: string, allocator := context.allocator) -> (code: []u8, err: string) {
	if e := dxbc_compiler_error(); e != "" {return nil, e}
	blob, errors: ^ID3DBlob
	target := strings.clone_to_cstring(profile, context.temp_allocator)
	entry_c := strings.clone_to_cstring(entry, context.temp_allocator)
	name_c := strings.clone_to_cstring(name, context.temp_allocator)
	hr := dxbc_state.compile(raw_data(text), uint(len(text)), name_c, nil, nil, entry_c, target, DXBC_COMPILE_FLAGS, 0, &blob, &errors)
	if errors != nil {
		p := errors.vtbl.GetBufferPointer(errors)
		n := int(errors.vtbl.GetBufferSize(errors))
		if hr < 0 || blob == nil {err = strings.clone(string((cast([^]u8)p)[:min(n, 600)]), allocator)}
		errors.vtbl.Release(errors)
	}
	if hr < 0 || blob == nil {
		if blob != nil {blob.vtbl.Release(blob)}
		if err == "" {err = fmt.aprintf("D3DCompile failed: %08x", u32(hr), allocator = allocator)}
		return nil, err
	}
	p := blob.vtbl.GetBufferPointer(blob)
	n := int(blob.vtbl.GetBufferSize(blob))
	code = make([]u8, n, allocator)
	copy(code, (cast([^]u8)p)[:n])
	blob.vtbl.Release(blob)
	return code, ""
}
