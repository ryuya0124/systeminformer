#!/usr/bin/env python3
"""Extract, compile, and validate System Informer's UI translation catalogs.

The ordinary extract/build/check commands need only Python 3.12's standard library.
The optional bootstrap command has its dependencies pinned in pyproject.toml.
"""
from __future__ import annotations

import argparse
import collections
import hashlib
import json
import re
import struct
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LOCDIR = ROOT / "localization"
BUILD = ROOT / "build/obj/localization"
LOCALES = {
    "ja": ("日本語", 0x11, 1), "en": ("English", 0x09, 1),
    "zh-CN": ("简体中文", 0x04, 2), "zh-TW": ("繁體中文（台灣）", 0x04, 1),
    "zh-HK": ("繁體中文（香港）", 0x04, 3), "hi": ("हिन्दी", 0x39, 1),
    "es": ("Español", 0x0a, 3), "fr": ("Français", 0x0c, 1),
    "de": ("Deutsch", 0x07, 1), "pt-BR": ("Português (Brasil)", 0x16, 1),
    "pt-PT": ("Português (Portugal)", 0x16, 2), "ru": ("Русский", 0x19, 1),
    "ar": ("العربية", 0x01, 1), "id": ("Bahasa Indonesia", 0x21, 1),
    "ko": ("한국어", 0x12, 1), "vi": ("Tiếng Việt", 0x2a, 1),
    "tr": ("Türkçe", 0x1f, 1), "it": ("Italiano", 0x10, 1),
    "pl": ("Polski", 0x15, 1), "cs": ("Čeština", 0x05, 1),
    "ms": ("Bahasa Melayu", 0x3e, 1), "ro": ("Română", 0x18, 1),
}
SOURCEDIRS = ["SystemInformer", "phlib", "plugins", "tools/CustomSetupTool", "tools/peview"]
UI_CALL = re.compile(
    r"(?:PhTranslate|PH_UI_TEXT|PhAdd(?:ListView|TreeNew)Column(?:Ex)?|PhCreateEMenuItem|"
    r"PhModifyEMenuItem|Pha?ChoiceDialog|PhCreateEMenuItemCallback|PhAdd(?:I?ListView|TreeNew)Column(?:Ex|Dpi|Ex2)?|PhSet(?:Window|DialogItem)Text|Set(?:Window|DlgItem)Text(?:W)?|"
    r"PhShow(?:Error|Warning|Information|Status|Message|ConfirmMessage|ContinueStatus|"
    r"TaskDialog|ChoiceDialog|ValueDialog|SingleChoiceDialog)|"
    r"PhCreate(?:PropertyPage|OptionsSection)|PhAddPropPage|PhAddTabControlTab|"
    r"PhAddComboBoxString|ComboBox_AddString|ListBox_AddString|"
    r"PhSet(?:ListView|TreeNew).*Text|PhAddLayoutItemEx|"
    r"TaskDialog(?:Indirect)?|MessageBox(?:W)?|SetupTranslate)\Z"
)
# Preserve complete printf and FormatMessage insertions, including Windows length
# modifiers. A literal %% is also protected. Keep their *order*, not just a set.
PLACEHOLDER = re.compile(
    r"%(?:\d+![^!]*!|(?:\d+\$)?[-+#0 ']*(?:\*|\d+)?(?:\.(?:\*|\d+))?"
    r"(?:I64|I32|I|hh|ll|[hljztwL])?[diuoxXfFeEgGaAcCsSpPnZ%]|\d+)"
)
TECHNICAL = {
    "System Informer", "Process Hacker", "Windows", "Windows NT", "Microsoft", "PEview",
    "CPU", "GPU", "RAM", "PID", "TID", "I/O", "I/O:", "TCP", "UDP", "TCP/IP", "IPv4", "IPv6",
    "HTTP", "HTTPS", "DNS", "URL", "URI", "DLL", "EXE", "PE", "PEB", "TEB", "SID", "GUID",
    "UUID", "LUID", "API", "APIs", "SDK", "TLS", "RSA", "SHA", "SHA1", "SHA256", "MD5",
    "ASLR", "DEP", "CFG", "CET", "ACG", "ARM", "ARM64", "ARM64EC", "x86", "x64", "WOW64",
    "NTFS", "ReFS", "FAT", "FAT32", "exFAT", "USB", "PCI", "PCIe", "SATA", "NVMe", "SCSI",
    "SMB", "RPC", "COM", "DCOM", "OLE", "CLR", ".NET", "WMI", "ETW", "DPC", "ISR", "IRP",
    "N/A", "N/A:", "OK", "KB", "MB", "GB", "TB", "B", "KiB", "MiB", "GiB", "TiB", "Hz",
    "kHz", "MHz", "GHz", "ms", "µs", "ns", "ms:", "FPS", "IOPS", "QPC", "QUIC", "WSL",
    "Wh", "mWh", "kWh", "Kbps", "Mbps", "Gbps", "Tbps", "Pbps", "Ebps", "Bps", "RPM", "gCO2e",
    "Ctrl", "Alt", "Shift", "Del", "Enter", "Esc", "Hex", "DPCs", "IRP_MJ",
    "VirusTotal", "Hybrid Analysis", "Hybrid-Analysis", "Jotti", "GitHub", "SourceForge.net", "SourceForge", "Win32", "Win64", "GeoLite", "GeoLite2", "MaxMind",
    "SQLite", "JSON", "XML", "UTF-8", "UTF-16", "Unicode", "ANSI", "OEM", "ASCII", "UAC",
}
TECHNICAL.update("""ABS ACE ACPI AI AM AMD64 APIC ASTA AVX BPP CF COW CRT CSR D1 D2 D3 D3DKMT DIR64 DPI DRAM EFI EH ELAM ETW F10 F5 F6 FQBN GDI GS HIGH HIGHLOW HWND IAT ID IFEO IME IO IP KSI L1 L2 L3 LDR LFH LFS LOW LSA LXSS MCP MFT MOV32 MT MTA MVID NET NPU NT NTA NTVDM NULL OS PCIE PCR PCRE2 PDO PLM PM POGO POINT RAPL RECT RVA SEH SMART SMBIOS SPC SRAT STA TPM UEFI UIA USER V2 VA VC WDDM WER WS XFG XOR""".split())
STATIC_UI_WORDS = {
    "Max", "Debugger", "Suspend", "Unload", "Waiting", "Idle", "Background", "Highest", "Lowest",
    "Initialized", "Running", "Terminated", "Transition", "Executive", "Suspended", "Creating",
    "Exiting", "Exited", "Finalizing", "Finalized", "Cleared", "Collected", "Closed", "Unspecified",
    "Loopback", "Broadcast", "Multicast", "Linklocal", "Unicast", "Firewall", "Overlay", "Crypto",
}


def ordinal(s: str) -> bytes:
    """UTF-16 code-unit order (bytewise UTF-16LE order would be incorrect)."""
    return s.encode("utf-16-be", errors="strict")


def resource_name(locale: str) -> str:
    return "PH_TRANSLATION_" + locale.replace("-", "_").upper()


def write_json(path: Path, data: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def read_text(path: Path) -> str:
    data = path.read_bytes()
    if data[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return data.decode("utf-16")
    return data.decode("utf-8-sig")


@dataclass
class Token:
    kind: str
    value: str
    start: int
    end: int
    line: int


def decode_c(body: str, rc: bool = False) -> str:
    if rc:
        body = body.replace('""', '\\"')
    out: list[str] = []
    i = 0
    escapes = {"n": "\n", "r": "\r", "t": "\t", "b": "\b", "f": "\f", "v": "\v",
               "a": "\a", "\\": "\\", '"': '"', "'": "'", "?": "?"}
    while i < len(body):
        if body[i] != "\\":
            out.append(body[i]); i += 1; continue
        i += 1
        if i >= len(body):
            out.append("\\"); break
        ch = body[i]
        if ch in escapes:
            out.append(escapes[ch]); i += 1
        elif ch in "\r\n":
            if ch == "\r" and i + 1 < len(body) and body[i + 1] == "\n": i += 1
            i += 1
        elif ch in "01234567":
            match = re.match(r"[0-7]{1,3}", body[i:]); out.append(chr(int(match[0], 8))); i += len(match[0])
        elif ch in "xXuU":
            limit = {"u": 4, "U": 8}.get(ch)
            match = re.match(r"[0-9a-fA-F]+", body[i + 1:])
            if not match: out.append("\\" + ch); i += 1; continue
            digits = match[0][:limit] if limit else match[0]
            out.append(chr(int(digits, 16))); i += len(digits) + 1
        else:
            out.append("\\" + ch); i += 1
    return "".join(out)


def tokenize(text: str, rc: bool = False) -> list[Token]:
    """Lex strings/comments before syntax; concatenate strings across comments."""
    pattern = re.compile(
        r'(?P<comment>//[^\r\n]*|/\*.*?\*/)|'
        r'(?P<string>(?:L|u8|u|U)?"(?:\\[\s\S]|' + (r'""|' if rc else '') + r'[^"\\])*")|'
        r"(?P<char>(?:L)?'(?:\\.|[^'\\])*')|(?P<number>0[xX][0-9A-Fa-f]+|\d+)|(?P<word>[A-Za-z_$][\w$]*)|(?P<other>\S)",
        re.DOTALL)
    result: list[Token] = []
    line = 1
    previous_end = 0
    for match in pattern.finditer(text):
        line += text.count("\n", previous_end, match.start())
        previous_end = match.start()
        kind = match.lastgroup
        if kind == "comment": continue
        raw = match[0]
        value = decode_c(raw[raw.index('"') + 1:-1], rc) if kind == "string" else raw
        if kind == "string" and result and result[-1].kind == "string":
            # Adjacent tokens are concatenated in C; no punctuation was skipped.
            result[-1].value += value; result[-1].end = match.end()
        else:
            result.append(Token(kind, value, match.start(), match.end(), line))
    return result


def resource_blocks(text: str) -> list[tuple[str, str, int, int]]:
    result = []
    tokens = tokenize(text, True)
    i = 0
    while i < len(tokens):
        token = tokens[i]
        kind = None
        if token.kind == "word" and token.value == "STRINGTABLE": kind = "STRINGTABLE"
        elif token.kind in ("word", "number") and i + 1 < len(tokens) and tokens[i + 1].value in ("DIALOGEX", "DIALOG", "MENU", "MENUEX"):
            # Resource definitions begin a physical line, never DESIGNINFO entries.
            before = text[text.rfind("\n", 0, token.start) + 1:token.start]
            if not before.strip(): kind = tokens[i + 1].value
        if kind:
            j = i + 1
            while j < len(tokens) and not (tokens[j].kind == "word" and tokens[j].value == "BEGIN"): j += 1
            depth = 1; j += 1
            while j < len(tokens) and depth:
                if tokens[j].kind != "string":
                    if tokens[j].value == "BEGIN": depth += 1
                    elif tokens[j].value == "END": depth -= 1
                j += 1
            if depth: raise ValueError("Unbalanced resource template")
            result.append((token.value, kind, token.start, tokens[j - 1].end)); i = j
        else: i += 1
    return result


def rc_display_tokens(block: str, kind: str) -> list[Token]:
    tokens = tokenize(block, True)
    if kind == "STRINGTABLE": return [t for t in tokens if t.kind == "string"]
    display = []
    for index, token in enumerate(tokens):
        if token.kind != "string": continue
        prev = tokens[index - 1].value if index else ""
        if prev in {"CAPTION", "LTEXT", "CTEXT", "RTEXT", "PUSHBUTTON", "DEFPUSHBUTTON", "GROUPBOX",
                    "CHECKBOX", "AUTOCHECKBOX", "RADIOBUTTON", "AUTORADIOBUTTON", "STATE3", "AUTO3STATE",
                    "CONTROL", "MENUITEM", "POPUP"}:
            line = block[block.rfind("\n", 0, token.start) + 1:block.find("\n", token.end) if "\n" in block[token.end:] else len(block)]
            if "NOT WS_VISIBLE" in line and re.fullmatch(r"[A-Za-z_]\w*", token.value): continue
            display.append(token)
    return display


def display_text(text: str, explicit: bool = False) -> bool:
    if not text or "\0" in text or not re.search(r"[A-Za-z]", text): return False
    if re.match(r"^(?:SELECT|INSERT|UPDATE|DELETE|CREATE|ALTER|DROP)\s+", text): return False
    if text.strip() in {"NT AUTHORITY", "NT SERVICE", "BUILTIN"}: return False
    if re.match(r"^[\s\"']*-[A-Za-z0-9]", text): return False
    if re.match(r"^(?:Software\\|SOFTWARE\\|System\\|HKEY_|\\(?:Device|Registry|SystemRoot)\\|[A-Za-z]:\\|https?://)", text): return False
    if re.fullmatch(r"[A-Za-z_]\w*_", text) or re.fullmatch(r"\.[A-Za-z0-9]+", text): return False
    if explicit: return True
    if "\\" in text: return False
    if ("_" in text or re.search(r"[a-z][A-Z]", text)) and text.strip() not in TECHNICAL: return False
    if re.search(r"(?:https?://|ftp://|\\\\|[A-Za-z]:\\|\\(?:Software|Registry|Device)|\bHKEY_|\bS-1-\d|\.(?:dll|exe|sys|pdb|xml|json)\b)", text, re.I): return False
    if re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*(?:\.[A-Za-z_0-9]+)+", text): return False
    if re.fullmatch(r"(?:[A-Z_0-9]+|[a-z_][A-Za-z_0-9]*[A-Z][A-Za-z_0-9]*)", text): return text in TECHNICAL
    return len(text.strip()) > 1


def runtime_strings(text: str, include_format_fragments: bool = True) -> list[tuple[Token, str]]:
    tokens = tokenize(text)
    stack: list[str] = []
    result = []
    for index, token in enumerate(tokens):
        if token.value == "(":
            prev = tokens[index - 1]
            stack.append(prev.value if prev.kind == "word" else "")
        elif token.value == ")":
            if stack: stack.pop()
        elif token.kind == "string" and text[token.start:token.end].lstrip().startswith("L\""):
            nearest = next((call for call in reversed(stack) if call), "")
            explicit = any(call in ("PhTranslate", "SetupTranslate") for call in stack)
            ui_call = next((call for call in reversed(stack) if UI_CALL.fullmatch(call)
                            and (include_format_fragments or call != "PhInitFormatS")), "")
            if nearest and not UI_CALL.fullmatch(nearest) and nearest not in {
                    "PhFormatString", "PhFormatString_V", "PhCreateString", "PhConcatStrings", "PhConcatStrings2",
                    "PhCreateString2", "PH_STRINGREF_INIT", "RTL_CONSTANT_STRING"}:
                ui_call = ""  # setting/file/registry getters nested in a UI call carry data
            if explicit or ui_call:
                if display_text(token.value, explicit): result.append((token, "runtime:" + ("explicit" if explicit else ui_call)))
            elif nearest in ("PH_STRINGREF_INIT", "RTL_CONSTANT_STRING", "PH_PLUGIN_MENU_INFORMATION"):
                # Static display tables are included only when natural-language words
                # are present. CamelCase protocol/setting identifiers are excluded.
                if display_text(token.value) and (" " in token.value or token.value in TECHNICAL or token.value in STATIC_UI_WORDS):
                    result.append((token, "runtime:display-table"))
    return result


def extract() -> dict:
    messages: dict[str, list[dict]] = collections.defaultdict(list)
    resources = []
    for directory in SOURCEDIRS:
        for path in sorted((ROOT / directory).rglob("*.rc")):
            if path.name == "version.rc": continue
            rel = path.relative_to(ROOT).as_posix(); text = read_text(path)
            blocks = resource_blocks(text)
            if not blocks: continue
            resources.append({"source": rel, "blocks": len(blocks)})
            for name, kind, start, end in blocks:
                block = text[start:end]
                for token in rc_display_tokens(block, kind):
                    if display_text(token.value, True):
                        messages[token.value].append({"source": rel, "line": text.count("\n", 0, start + token.start) + 1, "kind": "resource:" + kind, "resource": name})
        for path in sorted((ROOT / directory).rglob("*")):
            if path.suffix.lower() not in (".c", ".cpp", ".h") or any(part in ("obj", "bin") for part in path.parts):
                continue
            text = read_text(path); rel = path.relative_to(ROOT).as_posix()
            for token, kind in runtime_strings(text, directory != "phlib"):
                messages[token.value].append({"source": rel, "line": token.line, "kind": kind})
            if rel == "SystemInformer/proctree.c":
                for function in ("PhpGetProcessTreeMemoryColumnName", "PhpGetProcessTreeMemoryColumnTooltip"):
                    match = re.search(r"\b" + function + r"\([^)]*\)\s*\{", text)
                    if not match: continue
                    depth = 1; end = match.end()
                    while depth and end < len(text):
                        if text[end] == "{": depth += 1
                        elif text[end] == "}": depth -= 1
                        end += 1
                    for token in tokenize(text[match.end():end]):
                        if token.kind == "string" and display_text(token.value, True):
                            messages[token.value].append({"source": rel, "line": text.count("\n", 0, match.end() + token.start) + 1, "kind": "runtime:memory-column"})
    data = {"version": 1, "resources": resources, "messages": {k: messages[k] for k in sorted(messages, key=ordinal)}}
    write_json(LOCDIR / "sources.json", data)
    print(f"Extracted {len(messages)} unique messages, {sum(map(len, messages.values()))} occurrences, {len(resources)} resource files, {sum(r['blocks'] for r in resources)} templates", flush=True)
    return data


def rc_quote(text: str) -> str:
    return '"' + text.replace("\\", "\\\\").replace('"', '""').replace("\r", "\\r").replace("\n", "\\n").replace("\t", "\\t").replace("\b", "\\b") + '"'


def compile_catalog(messages: dict[str, str]) -> bytes:
    ordered = sorted(messages.items(), key=lambda item: ordinal(item[0]))
    data = bytearray(struct.pack("<4I", 0x314C4850, 1, len(ordered), 0))
    data.extend(bytes(len(ordered) * 8))
    for index, (source, target) in enumerate(ordered):
        if "\0" in source or "\0" in target: raise ValueError("Embedded NUL")
        sourceoff = len(data); data.extend(source.encode("utf-16-le") + b"\0\0")
        targetoff = len(data); data.extend(target.encode("utf-16-le") + b"\0\0")
        struct.pack_into("<II", data, 16 + index * 8, sourceoff, targetoff)
    return bytes(data)


def translated_resource(block: str, kind: str, messages: dict[str, str], locale: str) -> str:
    edits = [(token.start, token.end, rc_quote(messages.get(token.value, token.value))) for token in rc_display_tokens(block, kind)]
    for start, end, replacement in reversed(edits): block = block[:start] + replacement + block[end:]
    if kind in ("DIALOG", "DIALOGEX"):
        # Scale complete dialog geometry, preserving adjacency, alignment, and all
        # non-text controls. This leaves additional horizontal room for translations
        # without assigning new coordinates to individual controls or changing IDs.
        factor = 1.12 if locale.startswith(("zh", "ja", "ko")) else 1.30
        if locale == "en": factor = 1
        lines = block.splitlines()
        for index, line in enumerate(lines):
            if index == 0:
                match = re.match(r"(.*?\bDIALOG(?:EX)?\s+)(-?\d+)\s*,\s*(-?\d+)\s*,\s*(\d+)\s*,\s*(\d+)(.*)", line)
                if match: lines[index] = f"{match[1]}{match[2]}, {match[3]}, {round(int(match[4]) * factor)}, {match[5]}{match[6]}"
            elif re.match(r"\s*(?:LTEXT|CTEXT|RTEXT|PUSHBUTTON|DEFPUSHBUTTON|GROUPBOX|CHECKBOX|AUTOCHECKBOX|RADIOBUTTON|AUTORADIOBUTTON|STATE3|AUTO3STATE|CONTROL|EDITTEXT|COMBOBOX|LISTBOX|SCROLLBAR|ICON)\b", line):
                # The first run of four numeric comma-separated fields is x,y,w,h;
                # earlier resource IDs/classes/styles are symbolic or quoted.
                tokenline = tokenize(line, True)
                spans = [(t.start, t.end) for t in tokenline if t.kind == "string"]
                for match in re.finditer(r"(?<=,)(-?\d+),(-?\d+),(\d+),(\d+)(?=,|\s*$)", line):
                    if any(start <= match.start() < end for start, end in spans): continue
                    replacement = f"{round(int(match[1]) * factor)},{match[2]},{round(int(match[3]) * factor)},{match[4]}"
                    lines[index] = line[:match.start()] + replacement + line[match.end():]; break
        if locale == "ar":
            exstyle = next((index for index, line in enumerate(lines) if line.startswith("EXSTYLE ")), None)
            if exstyle is None:
                style = next(index for index, line in enumerate(lines) if line.startswith("STYLE "))
                lines.insert(style + 1, "EXSTYLE 0x00400000L | 0x00002000L")
            else: lines[exstyle] += " | 0x00400000L | 0x00002000L"
        block = "\n".join(lines)
    return block


def build() -> None:
    check(generated=False)
    manifest = json.loads((LOCDIR / "sources.json").read_text(encoding="utf-8"))
    catalogs = {}
    for locale in LOCALES:
        catalog = json.loads((LOCDIR / "locales" / f"{locale}.json").read_text(encoding="utf-8"))
        catalogs[locale] = catalog["messages"]
        binary = LOCDIR / "generated" / "catalogs" / f"{locale}.bin"
        binary.parent.mkdir(parents=True, exist_ok=True); binary.write_bytes(compile_catalog(catalog["messages"]))
    catalog_rc = ['// Generated by tools/localization/catalog.py. Do not edit.', 'LANGUAGE 0, 0']
    for locale in LOCALES:
        catalog_rc.append(f'{resource_name(locale)} RCDATA "localization/generated/catalogs/{locale}.bin"')
    (LOCDIR / "generated" / "catalogs.rc").write_text("\n".join(catalog_rc) + "\n", encoding="utf-8-sig")
    for entry in manifest["resources"]:
        source = entry["source"]; text = read_text(ROOT / source); blocks = resource_blocks(text)
        result = ['// Generated localized templates. Original non-text resources are retained by the including file.']
        for locale, (_, primary, sub) in LOCALES.items():
            if locale == "en": continue  # the including source already owns English
            result.extend([f"\n// {locale}", f"LANGUAGE 0x{primary:02x}, 0x{sub:02x}"])
            result.extend(translated_resource(text[start:end], kind, catalogs[locale], locale) + "\n" for _, kind, start, end in blocks)
        result.append("LANGUAGE LANG_ENGLISH, SUBLANG_ENGLISH_US")
        dest = LOCDIR / "generated" / "resources" / (source.replace("/", "_").replace(".rc", "") + ".rc")
        dest.parent.mkdir(parents=True, exist_ok=True); dest.write_text("\n".join(result) + "\n", encoding="utf-8-sig")
    print(f"Compiled {len(catalogs)} binary catalogs and {len(manifest['resources'])} localized resource files", flush=True)


def markup(text: str) -> tuple:
    """Protect format order, escaped ampersands, and exact menu shortcut suffix."""
    shortcut = re.split(r"[\t\b]", text, maxsplit=1)
    return (PLACEHOLDER.findall(text), text.count("&&"), len(re.findall(r"(?<!&)&(?!&)", shortcut[0])), shortcut[1:] if len(shortcut) > 1 else [])


def invariant(source: str, locale: str, policy: dict) -> bool:
    if source in policy["internal"]: return True
    if source in policy.get("technical_formats", {}): return True
    text = re.split(r"[\t\b]", source, maxsplit=1)[0]
    text = re.sub(r"\(&.\)", "", text)
    text = text.replace("&", "")
    text = PLACEHOLDER.sub("", text)
    terms = TECHNICAL | set(policy["symbols"]) | set(policy["units"]) | set(policy["cognates"].get(locale, []))
    for term in sorted(terms, key=len, reverse=True):
        text = re.sub(r"(?<!\w)" + re.escape(term) + r"(?!\w)", "", text)
    return re.search(r"[A-Za-z]{2,}", text) is None


def reviewed_label(text: str) -> str:
    """Compare a reviewed term across caption punctuation and accelerator forms."""
    text = re.split(r"[\t\b]", text, maxsplit=1)[0]
    text = re.sub(r"\(&.\)", "", text).replace("&&", "\0").replace("&", "").replace("\0", "&")
    return text.strip(" \r\n\t:.;,…()[]-：。；，（）【】").casefold()


def check(generated: bool = True) -> None:
    manifest = json.loads((LOCDIR / "sources.json").read_text(encoding="utf-8"))
    expected = set(manifest["messages"]); errors = []
    invariant_policy = json.loads((LOCDIR / "invariants.json").read_text(encoding="utf-8"))
    reviewed_path = LOCDIR / "reviewed-terms.json"
    reviewed_terms = json.loads(reviewed_path.read_text(encoding="utf-8")) if reviewed_path.exists() else {}
    reviewed_keys = {reviewed_label(source): translations for source, translations in reviewed_terms.items()}
    reviewed_variants = 0
    full_reviewed_entries = 0
    for locale, (name, _, _) in LOCALES.items():
        path = LOCDIR / "locales" / f"{locale}.json"
        catalog = json.loads(path.read_text(encoding="utf-8")); messages = catalog["messages"]
        locale_review_path = LOCDIR / f"reviewed-{locale}.json"
        full_review = json.loads(locale_review_path.read_text(encoding="utf-8")) if locale_review_path.exists() else {}
        if catalog["locale"] != locale or catalog["name"] != name or catalog["direction"] != ("rtl" if locale == "ar" else "ltr"): errors.append(f"{locale}: invalid metadata")
        actual_keys = set(messages)
        if actual_keys != expected:
            missing = expected - actual_keys
            detail = f"{locale}: missing {len(missing)}, stale {len(actual_keys - expected)}"
            if missing:
                detail += "; missing examples: " + ", ".join(repr(key) for key in sorted(missing)[:3])
            errors.append(detail)
        for source, target in messages.items():
            if not isinstance(target, str) or not target.strip() or "\0" in target: errors.append(f"{locale}: empty/invalid {source!r}"); continue
            if markup(source) != markup(target): errors.append(f"{locale}: placeholder/markup mismatch {source!r} => {target!r}")
            if locale != "en" and source == target and not invariant(source, locale, invariant_policy): errors.append(f"{locale}: unapproved English fallback {source!r}")
            if reviewed_label(source) in reviewed_keys:
                reviewed_variants += 1
                expected_translation = full_review[source][locale] if source in full_review else reviewed_keys[reviewed_label(source)][locale]
                if reviewed_label(target) != reviewed_label(expected_translation):
                    errors.append(f"{locale}: reviewed technical/action variant differs: {source!r} => {target!r}; expected {expected_translation!r}")
            if source in full_review:
                full_reviewed_entries += 1
                if target != full_review[source][locale]: errors.append(f"{locale}: full semantic review correction differs: {source!r}")
            try: target.encode("utf-16-le", errors="strict")
            except UnicodeError: errors.append(f"{locale}: invalid UTF16 {source!r}")
        binary = compile_catalog(messages)
        binary_path = LOCDIR / "generated/catalogs" / f"{locale}.bin"
        if generated and binary_path.exists():
            actual = binary_path.read_bytes()
            if actual != binary: errors.append(f"{locale}: generated binary is stale or differs from catalog")
            binary = actual
        if len(binary) < 16:
            errors.append(f"{locale}: truncated binary header"); continue
        magic, version, count, reserved = struct.unpack_from("<4I", binary)
        if (magic, version, count, reserved) != (0x314C4850, 1, len(messages), 0): errors.append(f"{locale}: invalid binary header")
        if count > (len(binary) - 16) // 8:
            errors.append(f"{locale}: entry table exceeds binary bounds"); continue
        previous = None
        for i in range(count):
            values = []
            for offset in struct.unpack_from("<II", binary, 16 + 8 * i):
                if offset < 16 + 8 * count or offset >= len(binary) or offset % 2: errors.append(f"{locale}: invalid string offset"); continue
                end = offset
                while end + 1 < len(binary) and binary[end:end + 2] != b"\0\0": end += 2
                if end + 1 >= len(binary): errors.append(f"{locale}: unterminated UTF16"); continue
                values.append(binary[offset:end].decode("utf-16-le"))
            if len(values) == 2:
                if previous is not None and ordinal(previous) >= ordinal(values[0]): errors.append(f"{locale}: unsorted binary")
                if messages[values[0]] != values[1]: errors.append(f"{locale}: binary round-trip mismatch")
                previous = values[0]
    if errors:
        print("\n".join(errors[:60])); raise SystemExit(f"{len(errors)} localization errors")
    print(f"PASS: {len(LOCALES)} complete catalogs × {len(expected)} messages; {reviewed_variants} reviewed term variants, {full_reviewed_entries} full-review corrections; metadata, placeholder order, accelerators, shortcuts, UTF16, PHL1 bounds and ordering", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["extract", "build", "check", "preflight"])
    command = parser.parse_args().command
    if command == "preflight":
        check(generated=False)
    else:
        {"extract": extract, "build": build, "check": check}[command]()


if __name__ == "__main__": main()
