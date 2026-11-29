#!/usr/bin/env python3
"""Run the production Lua controller and global UI glue with simulated engine APIs.

Requires liblua5.4; the fixtures are not a live renderer/gameplay test.
"""
import argparse
import ctypes
import ctypes.util
import hashlib
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    library = ctypes.util.find_library("lua5.4")
    if not library:
        raise SystemExit("liblua5.4 was not found")
    lua = ctypes.CDLL(library)
    state_type = ctypes.c_void_p
    lua.luaL_newstate.restype = state_type
    lua.luaL_openlibs.argtypes = [state_type]
    lua.lua_close.argtypes = [state_type]
    lua.luaL_loadfilex.argtypes = [state_type, ctypes.c_char_p, ctypes.c_char_p]
    lua.luaL_loadfilex.restype = ctypes.c_int
    lua.lua_pcallk.argtypes = [state_type, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ssize_t, ctypes.c_void_p]
    lua.lua_pcallk.restype = ctypes.c_int
    lua.lua_tolstring.argtypes = [state_type, ctypes.c_int, ctypes.POINTER(ctypes.c_size_t)]
    lua.lua_tolstring.restype = ctypes.c_char_p
    lua.lua_pushstring.argtypes = [state_type, ctypes.c_char_p]
    lua.lua_setglobal.argtypes = [state_type, ctypes.c_char_p]
    lua.lua_settop.argtypes = [state_type, ctypes.c_int]
    state = lua.luaL_newstate()
    lua.luaL_openlibs(state)
    syntax = []
    try:
        for filename in ("controller.lua", "global.lua"):
            path = root / "files/data/scripts/map_extractor" / filename
            status = lua.luaL_loadfilex(state, str(path).encode(), None)
            if status:
                raise RuntimeError(lua.lua_tolstring(state, -1, None).decode())
            syntax.append({"file": str(path.relative_to(root)), "sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "pass": True})
            lua.lua_settop(state, 0)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        for name, value in (("TEST_ROOT", str(root)), ("TEST_OUTPUT", str(args.output))):
            lua.lua_pushstring(state, value.encode())
            lua.lua_setglobal(state, name.encode())
        harness = Path(__file__).with_name("controller_spec.lua")
        status = lua.luaL_loadfilex(state, str(harness).encode(), None)
        if not status:
            status = lua.lua_pcallk(state, 0, 0, 0, 0, None)
        if status:
            raise RuntimeError(lua.lua_tolstring(state, -1, None).decode())
    finally:
        lua.lua_close(state)
    result = json.loads(args.output.read_text())
    # Every JSON run report created by the production serializer must parse too.
    for report in result.pop("serializedReports", []):
        decoded = json.loads(report)
        assert decoded["failed"] == len(decoded["failures"])
        assert decoded["remaining"] == max(0, decoded["total"] - decoded["processed"])
    result["syntax"] = syntax
    result["runtime"] = library
    result["scope"] = "Actual production Lua modules with engine-boundary fixtures; no OpenMW renderer or Windows executable run."
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps({"passed": result["passed"], "total": result["total"], "syntax_passed": len(syntax), "output": str(args.output)}))
    if result["passed"] != result["total"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
