#!/usr/bin/env python3
"""
fix_imgui_192.py
修复 ImGui-SharedDrawData 与 AImGui.cc 在 ImGui 1.92+ 下的编译错误。
针对以下错误：
- ImFontAtlas::TexWidth / TexHeight 被移除
- ImFontAtlas::TexPixelsAlpha8 / TexPixelsRGBA32 被移除
- ImGui_ImplOpenGL3_DestroyFontsTexture / CreateFontsTexture 被移除
- ImDrawCmd::TextureId 被移除
"""

import re
import sys
from pathlib import Path

# ---------- 配置：修改为你项目的实际路径 ----------
PROJECT_ROOT = Path("/media/wode/3ae32a44-af73-46a8-9aec-c24e84273ebd/home/wode/src/AndroidSurfaceImguiv3")

SHARED_DRAW_DATA = PROJECT_ROOT / "third_party/ImGui-SharedDrawData/modules/ImGuiSharedDrawData.h"
AIMGUI_CC       = PROJECT_ROOT / "src/common/AImGui.cc"

# ---------- 工具函数 ----------
def backup(path: Path):
    bak = path.with_suffix(path.suffix + ".bak")
    if not bak.exists():
        bak.write_bytes(path.read_bytes())
        print(f"[备份] {path.name} -> {bak.name}")

def apply_regex(path: Path, patterns, label: str):
    text = path.read_text(encoding="utf-8")
    orig = text
    for pat, repl in patterns:
        text, n = re.subn(pat, repl, text)
        if n:
            print(f"[{label}] {path.name}: 替换 {n} 处 -> {pat}")
    if text != orig:
        path.write_text(text, encoding="utf-8")
    else:
        print(f"[{label}] {path.name}: 未发现需要替换的内容")

# ---------- 1. 修复 ImGuiSharedDrawData.h ----------
def fix_shared_draw_data():
    if not SHARED_DRAW_DATA.exists():
        print(f"[跳过] 文件不存在: {SHARED_DRAW_DATA}")
        return

    backup(SHARED_DRAW_DATA)

    patterns = [
        # TexWidth -> TexData->Width
        (r'imguiIO\.Fonts->TexWidth', 'imguiIO.Fonts->TexData->Width'),
        # TexHeight -> TexData->Height
        (r'imguiIO\.Fonts->TexHeight', 'imguiIO.Fonts->TexData->Height'),
        # TexPixelsAlpha8 -> TexData->GetPixels()
        (r'imguiIO\.Fonts->TexPixelsAlpha8', 'imguiIO.Fonts->TexData->GetPixels()'),
        # TexPixelsRGBA32 -> TexData->GetPixels()
        (r'imguiIO\.Fonts->TexPixelsRGBA32', 'imguiIO.Fonts->TexData->GetPixels()'),
        # TexID -> TexData->TexID（仅用于后面的 AImGui.cc，但同一规则可复用）
        (r'imguiIO\.Fonts->TexID', 'imguiIO.Fonts->TexData->TexID'),
    ]

    apply_regex(SHARED_DRAW_DATA, patterns, "SharedDrawData")

    # 特殊处理：TexPixelsAlpha8 被替换后，原先的 `IM_FREE(...GetPixels())` 不再合法
    # 因为 GetPixels() 返回 const 指针，不能直接 free。改为手动释放并置空。
    text = SHARED_DRAW_DATA.read_text(encoding="utf-8")
    text = text.replace(
        "IM_FREE(imguiIO.Fonts->TexData->GetPixels());",
        "ImGui::MemFree((void*)imguiIO.Fonts->TexData->GetPixels());"
    )
    # 对于赋值 nullptr 的情况，GetPixels() 不可赋值，需要改为直接操作 Pixels 字段
    text = text.replace(
        "imguiIO.Fonts->TexData->GetPixels() = nullptr;",
        "imguiIO.Fonts->TexData->Pixels = nullptr;"
    )
    # 分配新缓冲的情况：需要写入 Pixels 字段
    text = text.replace(
        "imguiIO.Fonts->TexData->GetPixels() = reinterpret_cast<uint8_t *>(IM_ALLOC(newDataSize));",
        "imguiIO.Fonts->TexData->Pixels = reinterpret_cast<uint8_t *>(IM_ALLOC(newDataSize));"
    )
    SHARED_DRAW_DATA.write_text(text, encoding="utf-8")

    # 另外，原有的 memcpy 目标需要指向可写指针，若使用了 GetPixels() 需修正
    text = SHARED_DRAW_DATA.read_text(encoding="utf-8")
    text = text.replace(
        "memcpy(imguiIO.Fonts->TexData->GetPixels(), data.data() + readIndex, newDataSize);",
        "memcpy(imguiIO.Fonts->TexData->Pixels, data.data() + readIndex, newDataSize);"
    )
    SHARED_DRAW_DATA.write_text(text, encoding="utf-8")

# ---------- 2. 修复 AImGui.cc ----------
def fix_aimgui_cc():
    if not AIMGUI_CC.exists():
        print(f"[跳过] 文件不存在: {AIMGUI_CC}")
        return

    backup(AIMGUI_CC)
    text = AIMGUI_CC.read_text(encoding="utf-8")
    orig = text

    # 2.1 移除 ImGui_ImplOpenGL3_DestroyFontsTexture / CreateFontsTexture 调用
    # 这两行可能带有缩进和分号，整体删除所在行
    text = re.sub(
        r'^[ \t]*ImGui_ImplOpenGL3_DestroyFontsTexture\(\);[ \t]*\r?\n?',
        '', text, flags=re.MULTILINE
    )
    text = re.sub(
        r'^[ \t]*ImGui_ImplOpenGL3_CreateFontsTexture\(\);[ \t]*\r?\n?',
        '', text, flags=re.MULTILINE
    )

    # 2.2 修复 cmd.TextureId = ...  (ImDrawCmd::TextureId 被移除)
    # 1.92 中应使用 cmd.TexRef.SetTexID(...)
    text = re.sub(
        r'cmd\.TextureId\s*=\s*ImGui::GetIO\(\)\.Fonts->TexID\s*;',
        'cmd.TexRef.SetTexID(ImGui::GetIO().Fonts->TexData->TexID);',
        text
    )
    # 兼容旧写法中可能存在的其他 TextureId 赋值
    text = re.sub(
        r'cmd\.TextureId\s*=\s*([^;]+);',
        r'cmd.TexRef.SetTexID(\1);',
        text
    )

    if text != orig:
        AIMGUI_CC.write_text(text, encoding="utf-8")
        print(f"[AImGui.cc] 已应用修复。")
    else:
        print(f"[AImGui.cc] 未发现需要替换的内容。")

# ---------- 3. 可选：扫描残留旧 API ----------
def scan_remaining_old_api():
    old_symbols = [
        'TexWidth', 'TexHeight', 'TexPixelsAlpha8', 'TexPixelsRGBA32',
        'ImGui_ImplOpenGL3_DestroyFontsTexture',
        'ImGui_ImplOpenGL3_CreateFontsTexture',
        '.TextureId'
    ]
    print("\n[扫描] 检查残留旧 API ...")
    for path in [SHARED_DRAW_DATA, AIMGUI_CC]:
        if not path.exists():
            continue
        text = path.read_text(encoding="utf-8")
        for sym in old_symbols:
            if sym in text:
                # 找出所在行号
                for i, line in enumerate(text.splitlines(), 1):
                    if sym in line:
                        print(f"  {path.name}:{i}: 仍包含 '{sym}' -> {line.strip()}")
    print("[扫描] 完成。")

if __name__ == "__main__":
    print("=== ImGui 1.92+ 兼容性修复脚本 ===\n")
    fix_shared_draw_data()
    fix_aimgui_cc()
    scan_remaining_old_api()
    print("\n修复完成，请重新运行 make。")
