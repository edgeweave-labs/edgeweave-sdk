"""能力契約。定義只在 capabilities.toml；這裡讀 contract/gen.py 產生的檔案。"""
import importlib.util
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GEN = ROOT / "build" / "gen"
_SRC = ROOT / "contract" / "capabilities.toml"
_cache = None


def ensure_generated():
    """產生的檔案不存在或比 toml／gen.py 舊就重產（省得每個入口都要先 make）。"""
    target = GEN / "contract_defs.py"
    srcs = [_SRC, ROOT / "contract" / "gen.py", ROOT / "contract" / "types.py"]
    if not target.exists() or any(os.path.getmtime(s) > os.path.getmtime(target) for s in srcs):
        from contract import gen
        gen.generate()


def load():
    global _cache
    if _cache is None:
        ensure_generated()
        spec = importlib.util.spec_from_file_location("edgeweave_contract_defs", GEN / "contract_defs.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _cache = mod.CONTRACT
    return _cache


def checker(lenient=False):
    from contract.types import Checker
    return Checker(load(), lenient=lenient)
