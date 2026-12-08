'''
Iterative JSON parser.

Main API:

- ``pe_bridge_ijson.parse``: iterator returning parsing events with the object tree context,
  see ``pe_bridge_ijson.common.parse`` for docs.

- ``pe_bridge_ijson.items``: iterator returning Python objects found under a specified prefix,
  see ``pe_bridge_ijson.common.items`` for docs.

Top-level ``pe_bridge_ijson`` module exposes method from the pure Python backend. There's
also two other backends using the C library yajl in ``pe_bridge_ijson.backends`` that have
the same API and are faster under CPython.
'''
from pe_bridge_ijson.common import JSONError, IncompleteJSONError, ObjectBuilder

from pe_bridge_ijson.utils import coroutine, sendable_list
from .version import __version__

def get_backend(backend):
    """Import the backend named ``backend``"""
    import importlib
    return importlib.import_module('pe_bridge_ijson.backends.' + backend)

backend = get_backend('python')

basic_parse = backend.basic_parse
basic_parse_coro = backend.basic_parse_coro
parse = backend.parse
parse_coro = backend.parse_coro
items = backend.items
items_coro = backend.items_coro
kvitems = backend.kvitems
kvitems_coro = backend.kvitems_coro
basic_parse_async = backend.basic_parse_async
parse_async = backend.parse_async
items_async = backend.items_async
kvitems_async = backend.kvitems_async
backend = backend.backend