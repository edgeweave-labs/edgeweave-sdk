"""能力契約。定義只在 capabilities.toml；這裡讀 contract/gen.py 產生的檔案，再合上呼叫端（平台）交進來的額外契約片段。

這個資料夾不認識外掛：平台用 `set_extras(fn)` 註冊一個「回傳契約片段清單」的函式，或在呼叫時直接傳 `load(extra=[...])`。
一個片段是 {"types": {...}, "enums": {...}, "capabilities": {...}}（平台已經檢查過）。"""
import copy
import importlib.util
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# Build output: ./build, or EDGEWEAVE_BUILD (a platform that embeds the SDK points it at its own build folder, so the Python and C sides agree)
BUILD = Path(os.environ.get("EDGEWEAVE_BUILD") or ROOT / "build")
GEN = BUILD / "gen"
_SRC = ROOT / "contract" / "capabilities.toml"
_base = None
_cache = None
_extras = None


def ensure_generated():
    """產生的檔案不存在或比 toml／gen.py 舊就重產（省得每個入口都要先 make）。"""
    target = GEN / "contract_defs.py"
    srcs = [_SRC, ROOT / "contract" / "gen.py", ROOT / "contract" / "types.py"]
    if not target.exists() or any(os.path.getmtime(s) > os.path.getmtime(target) for s in srcs):
        from contract import gen
        gen.generate()


def base():
    """只有本體的契約（不含任何外掛）。外掛的載入檢查拿它當標準；不要修改回傳的字典。"""
    global _base
    if _base is None:
        ensure_generated()
        spec = importlib.util.spec_from_file_location("edgeweave_contract_defs", GEN / "contract_defs.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _base = mod.CONTRACT
    return _base


def merge(base_contract, fragments):
    """A copy of `base_contract` with the fragments merged in."""
    merged = copy.deepcopy(base_contract)
    for frag in fragments:
        merged["types"].update(frag["types"])
        merged["enums"].update(frag["enums"])
        merged["capabilities"].update(frag["capabilities"])
    return merged


def set_extras(fn):
    """Register the function that returns the extra contract fragments (the platform's plugins). It is called once per merge;
    the merged result is cached until `reset()`."""
    global _extras
    _extras = fn
    reset()


def load(extra=None):
    """The base contract plus extra fragments. `extra=[...]` merges exactly those (no cache). Without it the fragments of the
    registered `set_extras` function are merged on the first call and the result is cached."""
    global _cache
    if extra is not None:
        return merge(base(), extra)
    if _cache is None:
        _cache = merge(base(), _extras() if _extras else [])
    return _cache


def reset():
    """測試與設定變更用：丟掉合併的快取（plugins.configure／plugins.reset 會呼叫）。"""
    global _cache
    _cache = None


def checker(lenient=False):
    from contract.types import Checker
    return Checker(load(), lenient=lenient)
