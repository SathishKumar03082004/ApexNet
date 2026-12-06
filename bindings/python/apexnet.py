"""ctypes bindings for the ApexNet C API."""

import ctypes as C
from collections import namedtuple
import os
import sys


CONNECTING, CONNECTED, RECONNECTING, CLOSING, CLOSED, FAILED = 0, 1, 2, 3, 4, -1
LEFT, RIGHT, UP, DOWN = 1, 2, 4, 8
STARTED, PEER_CONNECTED, PEER_RECONNECTED, PEER_DISCONNECTED, SNAPSHOT, MESSAGE, PACKET, ERROR, STOPPED = range(1, 10)
Event = namedtuple("Event", "type peer tick packet_type channel data")


class _NativeEvent(C.Structure):
    _fields_ = [
        ("type", C.c_int), ("peer", C.c_uint32), ("tick", C.c_uint32),
        ("packet_type", C.c_uint16), ("channel", C.c_uint8),
        ("data", C.POINTER(C.c_uint8)), ("size", C.c_size_t),
    ]


_Callback = C.CFUNCTYPE(None, C.POINTER(_NativeEvent), C.c_void_p)


class Entity(C.Structure):
    _fields_ = [
        ("id", C.c_uint32), ("owner", C.c_uint32),
        ("x_milli", C.c_uint32), ("y_milli", C.c_uint32),
        ("type", C.c_uint16), ("reserved", C.c_uint16),
    ]


class Stats(C.Structure):
    _fields_ = [
        ("sent_bytes", C.c_uint64), ("received_bytes", C.c_uint64),
        ("acknowledged_batches", C.c_uint64), ("lost_batches", C.c_uint64),
        ("rtt_ms", C.c_double), ("jitter_ms", C.c_double),
        ("send_target_bytes_per_second", C.c_double),
    ]


def _load(path):
    name = {"win32": "apexnet.dll", "darwin": "libapexnet.dylib"}.get(sys.platform, "libapexnet.so")
    api = C.CDLL(path or os.environ.get("APEXNET_LIBRARY") or name)
    ptr, byte, integer, size = C.c_void_p, C.c_uint8, C.c_uint32, C.c_size_t
    pb = C.POINTER(byte)
    signatures = {
        "abi_version": (integer, ()),
        "last_error": (C.c_char_p, ()),
        "client_create": (ptr, (C.c_char_p, C.c_uint16, C.c_char_p, C.c_char_p)),
        "client_destroy": (None, (ptr,)),
        "client_pump": (C.c_int, (ptr,)),
        "client_disconnect": (None, (ptr,)),
        "client_set_input": (C.c_int, (ptr, byte)),
        "client_player_id": (integer, (ptr,)),
        "client_snapshot_tick": (integer, (ptr,)),
        "client_entities": (size, (ptr, C.POINTER(Entity), size)),
        "client_variable": (C.c_int, (ptr, integer, byte, C.POINTER(C.c_int32))),
        "client_stats": (C.c_int, (ptr, C.POINTER(Stats))),
        "client_rpc": (integer, (ptr, C.c_uint16, integer, pb, size)),
        "client_receive": (C.c_int, (ptr, pb, pb, size, C.POINTER(size))),
        "client_set_callback": (None, (ptr, _Callback, ptr)),
        "client_register_packet": (C.c_int, (ptr, C.c_uint16, size)),
        "client_send_packet": (C.c_int, (ptr, C.c_uint16, pb, size)),
    }
    for name, (result, args) in signatures.items():
        function = getattr(api, "apexnet_" + name)
        function.restype = result
        function.argtypes = args
    if api.apexnet_abi_version() != 1:
        raise RuntimeError("Unsupported ApexNet ABI")
    return api


class Client:
    """Create and pump on one application thread. Close when finished."""

    def __init__(self, address="127.0.0.1", port=45000, account=None, key=None, library=None):
        if not 1 <= port <= 65535:
            raise ValueError("Invalid UDP port")
        self._api = _load(library)
        self._handle = self._api.apexnet_client_create(
            address.encode("utf-8"), port,
            (account or os.environ.get("APEXNET_USER") or "player").encode("utf-8"),
            (key or os.environ.get("APEXNET_KEY") or "").encode("ascii"),
        )
        if not self._handle:
            raise RuntimeError(self._error())
        self._callback = None
        self._callback_error = None
        self._pumping = False

    def _error(self):
        return self._api.apexnet_last_error().decode("utf-8", errors="replace")

    def _get(self):
        if not self._handle:
            raise RuntimeError("ApexNet client is closed")
        return self._handle

    def pump(self):
        if self._pumping:
            raise RuntimeError("Cannot pump ApexNet from a callback")
        self._pumping = True
        try:
            status = self._api.apexnet_client_pump(self._get())
        finally:
            self._pumping = False
        if self._callback_error:
            failure, self._callback_error = self._callback_error, None
            raise failure
        if status == FAILED:
            raise RuntimeError(self._error())
        return status

    def set_input(self, direction):
        if not 0 <= direction <= 15 or not self._api.apexnet_client_set_input(self._get(), direction):
            raise ValueError("Invalid movement mask")

    @property
    def player_id(self):
        return self._api.apexnet_client_player_id(self._get())

    @property
    def snapshot_tick(self):
        return self._api.apexnet_client_snapshot_tick(self._get())

    def entities(self):
        handle = self._get()
        count = self._api.apexnet_client_entities(handle, None, 0)
        values = (Entity * count)()
        self._api.apexnet_client_entities(handle, values, count)
        return list(values)

    def variable(self, entity, key):
        value = C.c_int32()
        if self._api.apexnet_client_variable(self._get(), entity, key, C.byref(value)):
            return value.value
        return None

    def stats(self):
        result = Stats()
        self._api.apexnet_client_stats(self._get(), C.byref(result))
        return result

    def rpc(self, method, entity=0, arguments=b""):
        buffer = (C.c_uint8 * len(arguments)).from_buffer_copy(arguments)
        return self._api.apexnet_client_rpc(self._get(), method, entity, buffer, len(buffer))

    def receive(self):
        handle = self._get()
        channel, length = C.c_uint8(), C.c_size_t()
        if self._api.apexnet_client_receive(handle, C.byref(channel), None, 0, C.byref(length)) == 0:
            return None
        data = (C.c_uint8 * length.value)()
        if self._api.apexnet_client_receive(handle, C.byref(channel), data, len(data), C.byref(length)) == 1:
            return channel.value, bytes(data)
        return None

    def set_event_handler(self, handler):
        if self._pumping:
            raise RuntimeError("Cannot replace the ApexNet event handler during a callback")
        def dispatch(event, _userdata):
            try:
                event = event.contents
                copied = C.string_at(event.data, event.size) if event.size else b""
                handler(Event(event.type, event.peer, event.tick, event.packet_type, event.channel, copied))
            except BaseException as error:
                self._callback_error = error

        self._callback = _Callback(dispatch) if handler is not None else _Callback()
        self._api.apexnet_client_set_callback(self._get(), self._callback, None)

    def register_packet(self, packet_type, max_payload=1024):
        if not 1 <= packet_type <= 65535 or not 0 <= max_payload <= 1024:
            raise ValueError("Invalid ApexNet custom packet registration")
        return bool(self._api.apexnet_client_register_packet(self._get(), packet_type, max_payload))

    def send_packet(self, packet_type, data=b""):
        if not 1 <= packet_type <= 65535 or len(data) > 1024:
            raise ValueError("Invalid ApexNet custom packet")
        buffer = (C.c_uint8 * len(data)).from_buffer_copy(data)
        return bool(self._api.apexnet_client_send_packet(self._get(), packet_type, buffer, len(data)))

    def disconnect(self):
        self._api.apexnet_client_disconnect(self._get())

    def close(self):
        if self._pumping:
            raise RuntimeError("Cannot close ApexNet from a callback")
        if self._handle:
            self._api.apexnet_client_destroy(self._handle)
            self._handle = None
            self._callback = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()
