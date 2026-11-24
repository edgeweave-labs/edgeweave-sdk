"""BorrowLink on the Hub side: wire format, session, the Message profile.

A downstream repository may add modules to this package from its own `link/` folder (the platform keeps its BLE bridge there);
`extend_path` lets them sit next to these.
"""
from pkgutil import extend_path

__path__ = extend_path(__path__, __name__)
