#+build !windows
package main

// dxbc_compile for other hosts (dxbc.odin): the Direct3D 11 pack is built on Windows only (d3dcompiler_47.dll).

DXBC_COMPILE_FLAGS :: 0

dxbc_compiler_error :: proc() -> string {return "the Direct3D 11 shader pack is built on Windows only (d3dcompiler_47.dll)"}

dxbc_compile :: proc(text, profile, entry, name: string, allocator := context.allocator) -> (code: []u8, err: string) {
	return nil, dxbc_compiler_error()
}
