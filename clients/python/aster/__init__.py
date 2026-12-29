"""Client for the Aster vector database."""

from importlib import metadata as _metadata

from aster.client import (
    AsterConnectionError,
    AsterError,
    Client,
    ClientBuilder,
    Collection,
    CollectionBuilder,
    Document,
    DocumentBuilder,
    Group,
    Hit,
    Hits,
    NotFoundError,
    Query,
)

__all__ = [
    "AsterConnectionError",
    "AsterError",
    "Client",
    "ClientBuilder",
    "Collection",
    "CollectionBuilder",
    "Document",
    "DocumentBuilder",
    "Group",
    "Hit",
    "Hits",
    "NotFoundError",
    "Query",
]

try:
    __version__ = _metadata.version("aster-client")
except _metadata.PackageNotFoundError:  # used from a checkout
    __version__ = "0+unknown"
