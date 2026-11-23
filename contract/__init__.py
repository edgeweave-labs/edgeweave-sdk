"""能力契約。定義只在 capabilities.toml；這裡讀 contract/gen.py 產生的檔案，再合上外掛（plugins/）新增的部分。"""
import copy
import importlib.util
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GEN = ROOT / "build" / "gen"
_SRC = ROOT / "contract" / "capabilities.toml"
_base = None
_cache = None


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


def load():
    """本體契約加上已通過檢查的外掛（plugins.discover）。第一次呼叫時合併、之後快取。"""
    global _cache
    if _cache is None:
        import plugins
        merged = copy.deepcopy(base())
        for plugin in plugins.discover().loaded:
            plugin.merge_into(merged)
        _cache = merged
    return _cache


def reset():
    """測試與設定變更用：丟掉合併的快取（plugins.configure／plugins.reset 會呼叫）。"""
    global _cache
    _cache = None


def checker(lenient=False):
    from contract.types import Checker
    return Checker(load(), lenient=lenient)
