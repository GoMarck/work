"""Versioned TransferEngine API. The parent package retains the original API."""

from ._transfer_engine_v2 import (
    LOCAL_SEGMENT,
    Status,
    TransferError,
    MemoryDesc,
    StorageDesc,
    Permission,
    RequestOpcode,
    TransferState,
    TransferTaskStatus,
    TransferResult,
    BatchID,
    RequestID,
    Location,
    Request,
    TransferEngine,
)

__all__ = [
    "LOCAL_SEGMENT",
    "Status",
    "TransferError",
    "MemoryDesc",
    "StorageDesc",
    "Permission",
    "RequestOpcode",
    "TransferState",
    "TransferTaskStatus",
    "TransferResult",
    "BatchID",
    "RequestID",
    "Location",
    "Request",
    "TransferEngine",
]
