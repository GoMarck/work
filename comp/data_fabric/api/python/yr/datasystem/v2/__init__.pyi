from __future__ import annotations
from dataclasses import dataclass, field
from enum import Enum
from typing import Dict, Optional, Sequence, Tuple, Union, overload

LOCAL_SEGMENT = 0  # Resources registered by this engine.


class Status:
    @property
    def code(self) -> int: ...
    @property
    def message(self) -> str: ...


class TransferError(RuntimeError):
    status: Status


class MemoryDesc:
    """Memory layout supplied by the allocator."""
    ...


class StorageDesc:
    """Storage descriptor supplied by the allocator."""
    ...


class Permission(Enum):
    RDONLY = 0
    WRONLY = 1
    RDWR = 2


class RequestOpcode(Enum):
    READ = 0
    WRITE = 1


class TransferState(Enum):
    INITIAL = 0
    PENDING = 1
    INVALID = 2
    CANCELED = 3
    COMPLETED = 4
    TIMEOUT = 5
    FAILED = 6


@dataclass(frozen=True)
class TransferTaskStatus:
    state: TransferState
    error: Status


@dataclass(frozen=True)
class TransferResult:
    callStatus: Status
    overall: TransferTaskStatus
    tasks: Sequence[TransferTaskStatus]


class BatchID:
    """Engine-issued reference to batch results in this process."""
    ...


class RequestID:
    """Opaque request identifier, distinct from an integer wait duration."""
    ...


@dataclass(frozen=True)
class Location:
    @dataclass(frozen=True)
    class File:
        fileId: int  # Nonzero ID in the registered directory.

    @dataclass(frozen=True)
    class Object:
        key: bytes  # Complete object key within the registered bucket.

    locId: int
    member: Optional[Union[Location.File, Location.Object]] = None


@dataclass(frozen=True)
class Request:
    opcode: RequestOpcode
    source: int  # Initiator address. READ fills it. WRITE sends from it.
    targetId: int  # Provider segment, including for direct storage access.
    targetOffset: int
    length: int
    timeoutUs: int = field(default=0, kw_only=True)
    location: Optional[Location] = field(default=None, kw_only=True)  # Storage only.


class TransferEngine:
    """Transfer existing data. Control operations raise TransferError on failure."""

    @dataclass
    class Config:
        """P2P configuration. Values in transports are JSON object strings."""
        ip: str = ""
        transports: Dict[str, str] = field(default_factory=dict)

    def __init__(self, config: Optional[TransferEngine.Config] = None) -> None:
        """Create one engine with its own local segment.
        @param[in] config Instance configuration. Use None for the defaults.
        """
        ...

    def finalize(self) -> None:
        """Stop accepting work and start cleanup. Keep any remaining registered buffers alive."""
        ...

    def available(self) -> bool:
        """Check whether the engine is ready.
        @return True when the engine is accepting work and has a ready backend.
        """
        ...

    def get_local_address(self) -> str:
        """Get the local control address after P2P initialization.
        @return The control address in ip:port form for a peer to open.
        """
        ...

    def transfer_sync(self, requests: Sequence[Request]) -> TransferResult:
        """Wait for every request to finish and all accesses to end.
        Each request has its own execution timeout.
        @param[in] requests Nonempty sequence of reads and writes in submission order.
        @return A TransferResult. Check callStatus and then each task.
        """
        ...

    def transfer_async(self, requests: Sequence[Request]) -> Tuple[BatchID, Sequence[RequestID]]:
        """Submit a batch. Raise TransferError on batch rejection.
        @param[in] requests Nonempty sequence. Keep buffers valid until each request ends.
        @return A local batch handle and one request ID per input in order.
        """
        ...

    @overload
    def wait(self, batchId: BatchID, timeoutUs: int = -1) -> Status:
        """Wait for the batch without canceling or consuming results.
        @param[in] batchId Batch issued by this engine.
        @param[in] timeoutUs Wait in microseconds, -1 to wait indefinitely or 0 to query.
        @return K_PENDING while any request is active, otherwise the batch outcome.
        """
        ...

    @overload
    def wait(self, batchId: BatchID, requestId: RequestID, timeoutUs: int = -1) -> Status:
        """Wait for one request without waiting for the others.
        @param[in] batchId Batch issued by this engine.
        @param[in] requestId ID issued for this request in the batch.
        @param[in] timeoutUs Wait in microseconds, -1 to wait indefinitely or 0 to query.
        @return K_PENDING if still active, otherwise the request status, or a call error.
        """
        ...

    def cancel_transfer(self, batchId: BatchID, requestId: RequestID) -> Status:
        """Request cancellation. Use wait to confirm the final outcome.
        @param[in] batchId Batch issued by this engine.
        @param[in] requestId ID issued for this request in the batch.
        @return K_OK if accepted or K_NOT_SUPPORTED if independent cancellation is unavailable.
        """
        ...

    @overload
    def register_memory(self, desc: MemoryDesc,
                        mode: Permission = Permission.RDWR) -> None:
        """Register the initialized native memory blocks described by the allocator.
        @param[in] desc Snapshot of block ranges and known attributes.
        @param[in] mode Peer access limit for all blocks. Defaults to read and write.
        """
        ...

    @overload
    def register_memory(self, ranges: Sequence[Tuple[int, int]],
                        mode: Permission = Permission.RDWR) -> None:
        """Probe external memory and check all ranges as one batch.
        @param[in] ranges Nonempty sequence of (base address, byte count) pairs.
        @param[in] mode Peer access limit for all ranges. Defaults to read and write.
        """
        ...

    @overload
    def unregister_memory(self, desc: MemoryDesc) -> None:
        """Drain the original allocator batch without freeing its memory.
        @param[in] desc Original allocator snapshot or its unchanged equivalent.
        """
        ...

    @overload
    def unregister_memory(self, ranges: Sequence[Tuple[int, int]]) -> None:
        """Drain the original external batch without freeing its memory.
        @param[in] ranges All original (base address, byte count) pairs.
        """
        ...

    def register_storage(self, desc: StorageDesc,
                         mode: Permission = Permission.RDWR) -> None:
        """Add a storage scope to the local segment without reserving space.
        @param[in] desc Snapshot returned by StorageAllocator::Describe().
        @param[in] mode Peer access limit for this instance. Defaults to read and write.
        """
        ...

    def unregister_storage(self, desc: StorageDesc) -> None:
        """Drain and unregister storage without freeing its allocations.
        @param[in] desc Original registration snapshot or an equivalent one from the same instance.
        """
        ...

    def open_segment(self, peer: str) -> int:
        """Confirm per-range read/write permissions and cache descriptors without connecting data paths.
        @param[in] peer Control address of the publishing engine in ip:port form.
        @return The engine-local handle for this peer address. Authorization can be refreshed in place.
        """
        ...

    def close_segment(self, segment: int) -> None:
        """Close a segment reference after pending accesses finish.
        @param[in] segment ID returned by open_segment. The last successful close invalidates the ID.
        """
        ...
