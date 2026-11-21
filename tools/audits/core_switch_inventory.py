#!/usr/bin/env python3
"""Inventory core/renderer controls; select additional modules with --scope.

Run from any directory; JSON goes to stdout. Conditions are lexical guards, not
an attempted preprocessor evaluation. Reviewed defaults and platform limits are
in the reviewed core/renderer audit reports under
design-docs/core-audit-20260922/ on the notes_recipes branch.
"""
import argparse
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCOPES = {
    "pc": "emusyne-lib/src/system/pc",
    "xbox": "emusyne-lib/src/system/xbox",
    "dreamcast": "emusyne-lib/src/system/dreamcast",
    "sh4": "emusyne-lib/src/component/cpu/sh4",
    "dc-host-boundary": [
        "emusyne-host/hvf/dc_el1.cpp",
        "emusyne-host/boards/dc_el1.h",
        "emusyne-host/boards/dc_el1_mmu.h",
        "emusyne-host/resident/el1_execution_mode.h",
        "emusyne-lib/src/helpers/mir_code_allocator.h",
        "emusyne-lib/src/helpers/work_pool.h",
    ],
    "x86": "emusyne-lib/src/component/cpu/x86",
    "arm32": "emusyne-lib/src/component/cpu/arm32",
    "sh2": "emusyne-lib/src/component/mcu/sh7604",
    "32x": "emusyne-lib/src/system/genesis/mars",
    "sh2-board-boundary": [
        "emusyne-lib/src/system/genesis/genesis.cpp",
        "emusyne-lib/src/system/genesis/genesis_bus.cpp",
        "emusyne-lib/src/system/genesis/genesis_bus.h",
        "emusyne-lib/src/machines/sys_interface.cpp",
        "emusyne-lib/src/helpers/debug.h",
    ],
    "m68k": "emusyne-lib/src/component/cpu/m680x0-fast",
    "mac": "emusyne-lib/src/system/mac",
    "mac-device-boundary": [
        "emusyne-lib/src/component/scsi",
        "emusyne-lib/src/component/misc/apple_iwm",
        "emusyne-lib/src/component/misc/apple_adb",
        "emusyne-lib/src/component/misc/via6522",
        "emusyne-lib/src/component/misc/z8530",
        "emusyne-lib/src/helpers/debug.h",
        "emusyne-lib/src/helpers/catalog_hid_common.h",
        "emusyne-lib/src/helpers/sys_interface.h",
    ],
    "dc-renderer": [
        "emusyne-vulkan/src/render/dc_renderer_vk.cpp",
        "emusyne-vulkan/src/render/dc_renderer_vk.h",
        "emusyne-vulkan/src/render/dc_renderer_vk_internal.h",
        "emusyne-vulkan/src/render/dc_renderer_textures_vk.cpp",
        "emusyne-vulkan/src/render/dc_renderer_draw_vk.cpp",
        "emusyne-vulkan/src/render/dc_renderer_framebuffer_vk.cpp",
        "emusyne-vulkan/src/render/shaders/dc_shading.glsl",
        "emusyne-vulkan/src/render/shaders/dc_fragment_state.inc",
        *["emusyne-vulkan/src/render/shaders/" + name for name in (
            "dc_snap.vert", "dc_snap.frag", "dc_snap_oit.frag", "dc_snap_oit_nolock.frag",
            "dc_modvol.frag", "dc_modshadow.frag", "dc_resolve.vert", "dc_resolve.frag",
            "dc_oit_resolve.frag")],
    ],
    "glide-renderer": [
        "emusyne-lib/src/system/pc/pc_glide.cpp",
        "emusyne-lib/src/system/pc/pc_glide.h",
        "emusyne-lib/src/system/pc/pc_glide_calls.inc",
        "emusyne-lib/src/system/pc/pc_glide",
        "emusyne-vulkan/src/render/pc_glide_renderer_vk.cpp",
        "emusyne-vulkan/src/render/pc_glide_renderer_vk.h",
        "emusyne-vulkan/src/render/pc_glide_renderer",
        "emusyne-vulkan/src/render/pc_glide_display_vk.cpp",
        "emusyne-vulkan/src/render/shaders/pc_glide.vert",
        "emusyne-vulkan/src/render/shaders/pc_glide.frag",
        "emusyne-vulkan/src/render/shaders/pc_glide_display.vert",
        "emusyne-vulkan/src/render/shaders/pc_glide_display.frag",
    ],
    "render-boundary": [
        "emusyne-vulkan/src/render/vk_context.cpp",
        "emusyne-vulkan/src/render/vk_context.h",
        "emusyne-gui/src/application.cpp",
        "emusyne-gui/src/dc_render_async.inc",
        "emusyne-gui/src/emu_thread.h",
        "emusyne-gui/src/application.h",
        "emusyne-gui/src/dc_gpu_headless_main.cpp",
    ],
}
DEFAULT_SCOPES = ("pc", "xbox", "dreamcast", "sh4")
EXTRAS = ["emusyne-lib/src/helpers/dc_diag.h",
          "emusyne-lib/src/helpers/debug.h",
          "emusyne-vulkan/src/render/nvxx_renderer_vk.cpp",
          "emusyne-vulkan/src/render/nvxx_vertices_vk.cpp",
          "emusyne-vulkan/src/render/nvxx_textures_vk.cpp",
          "emusyne-vulkan/src/render/nvxx_surfaces_vk.cpp",
          "emusyne-vulkan/src/render/nvxx_display_vk.cpp",
          "emusyne-vulkan/src/render/nvxx_memory_vk.cpp",
          "emusyne-vulkan/src/render/nvxx_host_renderer_vk.cpp",
          "emusyne-host/hvf/pc_el1.cpp",
          "emusyne-host/boards/pc_el1_forwarders.cpp"]
# Preserve strings and line numbers while excluding commented-out code.
TOKENS = re.compile(r'"(?:\\.|[^"\\])*"|[0-9](?:[A-Za-z0-9_.]|\'(?=[A-Za-z0-9_]))*|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*[\s\S]*?\*/')

def uncomment(text):
    return TOKENS.sub(lambda m: re.sub(r'[^\n]', ' ', m[0]) if m[0].startswith(('//', '/*')) else m[0], text)

def inventory(scope_names=DEFAULT_SCOPES, root=ROOT):
    source_root = Path(root).resolve()
    scopes = {name: SCOPES[name] for name in scope_names}
    extras = EXTRAS if set(scope_names).intersection(DEFAULT_SCOPES) else []
    files = {}
    for scope, roots in scopes.items():
        for relative_root in [roots] if isinstance(roots, str) else roots:
            path = source_root / relative_root
            if not path.exists():
                raise FileNotFoundError(path)
            for p in path.rglob('*') if path.is_dir() else [path]:
                if p.suffix in ('.cpp', '.h', '.inc', '.inl', '.vert', '.frag', '.comp', '.glsl'):
                    files.setdefault(p, scope)
    files.update({source_root / p: "boundary" for p in extras})
    result = {"scope": scopes, "boundary_files": extras, "files": [],
              "conditions": [], "defines": [], "environment": [],
              "environment_indirect_calls": [], "control_literals": [],
              "constant_booleans": [], "literal_branches": [],
              "option_handlers": [], "catalogue_options": [],
              "option_registrations": []}
    for path, scope in sorted(files.items()):
        rel = str(path.relative_to(source_root))
        raw = path.read_text()
        text = uncomment(raw)
        result["files"].append({"path": rel, "scope": scope, "lines": len(raw.splitlines())})
        stack = []
        guards = {}
        lines = text.splitlines()
        i = 0
        while i < len(lines):
            number = i + 1
            line = lines[i]
            while line.rstrip().endswith('\\') and i + 1 < len(lines):
                i += 1
                line = line.rstrip()[:-1] + lines[i]
            m = re.match(r'\s*#\s*(if|ifdef|ifndef|elif|else|endif|define)\b(.*)', line)
            loc = {"path": rel, "line": number, "scope": scope}
            if m:
                kind, value = m[1], m[2].strip()
                if kind in ("if", "ifdef", "ifndef", "elif"):
                    result["conditions"].append({**loc, "directive": kind, "expression": value})
                if kind in ("if", "ifdef", "ifndef"):
                    stack.append({"seen": [f'{kind} {value}'], "current": f'{kind} {value}'})
                elif kind == 'elif':
                    stack[-1]["current"] = 'not (' + ' OR '.join(stack[-1]["seen"]) + ') AND (' + value + ')'
                    stack[-1]["seen"].append(value)
                elif kind == 'else':
                    stack[-1]["current"] = 'not (' + ' OR '.join(stack[-1]["seen"]) + ')'
                elif kind == 'endif':
                    stack.pop()
                elif kind == 'define':
                    result["defines"].append({**loc, "definition": value, "guards": [s["current"] for s in stack]})
            for n in range(number, i + 2):
                guards[n] = [s["current"] for s in stack]
            i += 1
        if stack:
            raise ValueError(f'Unbalanced preprocessor guards: {rel}')
        def record(match, **data):
            n = text.count('\n', 0, match.start()) + 1
            return {"path": rel, "line": n, "scope": scope, "guards": guards.get(n, []), **data}
        for m in re.finditer(r'\bgetenv\s*\(\s*"([^"]+)"', text):
            result["environment"].append(record(m, name=m[1]))
        for m in re.finditer(r'\bgetenv\s*\(\s*([^\n)]+)\)', text):
            if not m[1].startswith('"'):
                result["environment_indirect_calls"].append(record(m, expression=m[1].strip()))
        # Includes wrapper-call keys and rejection lists. These are references
        # to review, not a claim that every string names an accepted setting.
        for m in re.finditer(r'"((?:PC_|X86_|DC_|ARM32_|SH2_|M68K_|MARS_|JOC_|DBG_|GUI_|VK_)[A-Z0-9_]+)"', text):
            result["control_literals"].append(record(m, name=m[1]))
        # Review candidates, not necessarily feature switches: architectural
        # traits also use literal constexpr booleans.
        for m in re.finditer(r'\bconstexpr\s+bool\s+(\w+)\s*[={]\s*(true|false)\b', text):
            result["constant_booleans"].append(record(m, name=m[1], value=m[2]))
        for m in re.finditer(r'\bif\s*\(\s*(false|true|0|1)\s*\)', text):
            result["literal_branches"].append(record(m, value=m[1]))
        for m in re.finditer(r'\bstrcmp\s*\(\s*key\s*,\s*"([^"]+)"', text):
            result["option_handlers"].append(record(m, name=m[1]))
        for m in re.finditer(r'\bCT_(CORE|FRONTEND)_OPTION_(BOOL|CHOICE)\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)"\s*,\s*([^,\n]+)', text):
            result["catalogue_options"].append(record(m, owner=m[1], kind=m[2], name=m[3], label=m[4], default=m[5].strip()))
        # Older worktrees register controls with add_enum/add_bool rather than CT_*.
        # Enum defaults live in subsequent .value assignments and need source review.
        for m in re.finditer(r'\badd_(bool(?:_rt)?|enum|button)\s*\(\s*"([^"]+)"\s*,\s*"([^"]+)"(?:\s*,\s*([^,)\n]+))?', text):
            result["option_registrations"].append(record(m, kind=m[1], name=m[2], label=m[3], default=m[4].strip() if m[4] else None))
    return result

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--scope', action='append', choices=SCOPES,
                        help='Scope to scan; repeat to combine (default: PC/Xbox/Dreamcast/SH4)')
    parser.add_argument('--root', type=Path, default=ROOT,
                        help='Source worktree to read (default: this scanner’s checkout)')
    args = parser.parse_args()
    print(json.dumps(inventory(args.scope or DEFAULT_SCOPES, args.root), indent=2))
