"""Privileged zero-copy CDSP daemon for Immersive VR OpenXR upscaling on Steam Frame."""

import argparse
import array
import mmap
import os
from pathlib import Path
import select
import signal
import socket
import struct
import sys
import tempfile
import time

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from scripts import steamframe_cdsp as cdsp
from scripts import vr_cdsp_kernel as vk

MAGIC = 0x52564653  # "SFVR"
PROTO_VERSION = 1
DEFAULT_SOCKET = "/tmp/sf-vr-cdsp.sock"

OP_HELLO = 1
OP_RUN_STRIP = 2
OP_IDLE = 3
OP_PING = 4

STATUS_OK = 0
STATUS_BUSY = 1
STATUS_BAD_REQ = 2
STATUS_ERROR = 3

REQ_STRUCT = struct.Struct("<8I")
RESP_STRUCT = struct.Struct("<8I")


class _MockVrSession:
    """In-memory memfd/tempfile session for offline IPC & OpenXR layer testing without hardware."""

    def __init__(self, weights):
        self.weights = weights
        self.dmabuf_bytes = 0x2000000
        self.wgt_offset = 0x1A40000
        self.io_base = 0x1A50000
        self.win_hi = 0x1FF0000
        if hasattr(os, "memfd_create"):
            self._fd = os.memfd_create("sf-vr-mock-udmabuf", 0)
            os.ftruncate(self._fd, self.dmabuf_bytes)
            self._tmp = None
        else:
            self._tmp = tempfile.TemporaryFile()
            self._tmp.truncate(self.dmabuf_bytes)
            self._fd = self._tmp.fileno()
        self.memory = mmap.mmap(self._fd, self.dmabuf_bytes, access=mmap.ACCESS_WRITE)

    @property
    def dmabuf_fd(self) -> int:
        return self._fd

    def idle(self):
        pass

    def run_strip(self, mw: int, mh_in: int, y_keep0: int, mh_out: int, d_in: int, d_out: int) -> float:
        import numpy as np

        bpr = (mw + 31) // 32
        in_bytes = mh_in * bpr * 1536
        raw_in = bytes(self.memory[d_in : d_in + in_bytes])
        arr = (
            np.frombuffer(raw_in, dtype=np.uint8)
            .reshape(mh_in, bpr, 12, 2, 32, 2)
            .transpose(0, 1, 4, 2, 3, 5)
            .reshape(mh_in, bpr * 32, 48)[:, :mw, :]
        )
        rgb_in = arr.reshape(mh_in, mw, 4, 4, 3).transpose(0, 2, 1, 3, 4).reshape(mh_in * 4, mw * 4, 3)
        rgb_out = vk.emulate_vr_s2d_u8(rgb_in, self.weights, y_keep0=y_keep0, mh_out=mh_out)
        # Pack output back into vr_s2d_u8 DDR layout:
        crd = rgb_out.reshape(mh_out, 8, mw, 8, 3).transpose(0, 2, 4, 1, 3).reshape(mh_out, mw, 192)
        pad_out = np.zeros((mh_out, bpr * 32, 192), dtype=np.uint8)
        pad_out[:, :mw, :] = crd
        raw_out = (
            pad_out.reshape(mh_out, bpr, 32, 48, 2, 2)
            .transpose(0, 1, 3, 4, 2, 5)
            .copy()
            .tobytes()
        )
        self.memory[d_out : d_out + len(raw_out)] = raw_out
        return 1.5

    def close(self):
        self.memory.close()
        if self._tmp is not None:
            self._tmp.close()
        else:
            os.close(self._fd)


def recv_exact(conn: socket.socket, size: int) -> bytes | None:
    buf = bytearray(size)
    view = memoryview(buf)
    got = 0
    while got < size:
        chunk = conn.recv_into(view[got:], size - got)
        if chunk == 0:
            return None if got == 0 else None
        got += chunk
    return bytes(buf)


def send_hello(conn: socket.socket, resp_bytes: bytes, fd: int):
    fds = array.array("i", [fd])
    conn.sendmsg([resp_bytes], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, fds.tobytes())])


def validate_strip_request(mw, mh_in, y_keep0, mh_out, d_in, d_out, io_base, win_hi):
    if not (1 <= mw <= 256 and 1 <= mh_in <= 256 and 1 <= mh_out <= mh_in):
        return False
    if y_keep0 >= mh_in or mh_out > mh_in - y_keep0:
        return False
    if (d_in | d_out) & 127:
        return False
    bpr = (mw + 31) >> 5
    in_bytes = mh_in * bpr * 1536
    out_bytes = mh_out * bpr * 6144
    if not (io_base <= d_in and d_in + in_bytes <= win_hi):
        return False
    if not (io_base <= d_out and d_out + out_bytes <= win_hi):
        return False
    if d_in < d_out + out_bytes and d_out < d_in + in_bytes:
        return False
    return True


class VrCdspDaemon:
    def __init__(
        self,
        session,
        socket_path: Path,
        *,
        socket_mode: int = 0o666,
        idle_timeout_s: float = 0.5,
        simulate_busy_every: int = 0,
    ):
        self.session = session
        self.socket_path = Path(socket_path)
        self.socket_mode = socket_mode
        self.idle_timeout_s = idle_timeout_s
        self.simulate_busy_every = simulate_busy_every
        self.jobs_ok = 0
        self.jobs_busy = 0
        self._run_counter = 0
        self._last_job_t = time.monotonic()
        self.running = True

    def handle_request(self, conn: socket.socket, raw: bytes) -> bool:
        magic, op, mw, mh_in, y_keep0, mh_out, d_in, d_out = REQ_STRUCT.unpack(raw)
        io_base = self.session.io_base
        io_bytes = self.session.win_hi - io_base
        wgt_off = self.session.wgt_offset

        if magic != MAGIC:
            conn.sendall(RESP_STRUCT.pack(MAGIC, STATUS_BAD_REQ, 0, 0, io_base, io_bytes, wgt_off, 0))
            return False

        if op == OP_HELLO:
            resp = RESP_STRUCT.pack(
                MAGIC,
                STATUS_OK,
                PROTO_VERSION,
                0x2000000,
                io_base,
                io_bytes,
                wgt_off,
                0,
            )
            send_hello(conn, resp, self.session.dmabuf_fd)
            return True

        if op == OP_IDLE:
            self.session.idle()
            conn.sendall(RESP_STRUCT.pack(MAGIC, STATUS_OK, 0, 0, io_base, io_bytes, wgt_off, 0))
            return True

        if op == OP_PING:
            conn.sendall(
                RESP_STRUCT.pack(
                    MAGIC, STATUS_OK, self.jobs_ok, self.jobs_busy, io_base, io_bytes, wgt_off, 0
                )
            )
            return True

        if op != OP_RUN_STRIP or not validate_strip_request(
            mw, mh_in, y_keep0, mh_out, d_in, d_out, io_base, self.session.win_hi
        ):
            conn.sendall(RESP_STRUCT.pack(MAGIC, STATUS_BAD_REQ, 0, 0, io_base, io_bytes, wgt_off, 0))
            return True

        self._run_counter += 1
        if self.simulate_busy_every > 0 and (self._run_counter % self.simulate_busy_every) == 0:
            self.jobs_busy += 1
            conn.sendall(RESP_STRUCT.pack(MAGIC, STATUS_BUSY, 0, 0, io_base, io_bytes, wgt_off, 1))
            return True

        cdsp.ensure_upstream_paths()
        from framenpu_cdsp import DeviceBusy

        try:
            dsp_ms = self.session.run_strip(mw, mh_in, y_keep0, mh_out, d_in, d_out)
        except DeviceBusy:
            self.jobs_busy += 1
            conn.sendall(RESP_STRUCT.pack(MAGIC, STATUS_BUSY, 0, 0, io_base, io_bytes, wgt_off, 2))
            return True

        self.jobs_ok += 1
        self._last_job_t = time.monotonic()
        bands = (mh_out + 35) // 36
        conn.sendall(
            RESP_STRUCT.pack(
                MAGIC,
                STATUS_OK,
                int(round(dsp_ms * 1000.0)),
                bands,
                io_base,
                io_bytes,
                wgt_off,
                0,
            )
        )
        return True

    def serve(self, *, max_clients: int = 0):
        self.socket_path.parent.mkdir(parents=True, exist_ok=True)
        if self.socket_path.exists():
            self.socket_path.unlink()
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            srv.bind(str(self.socket_path))
            os.chmod(self.socket_path, self.socket_mode)
            srv.listen(4)
            print(f"sf_vr_cdspd READY on {self.socket_path}", flush=True)

            served = 0
            clients: list[socket.socket] = []
            try:
                while self.running:
                    readable, _, _ = select.select([srv, *clients], [], [], 0.1)
                    if not readable:
                        if time.monotonic() - self._last_job_t >= self.idle_timeout_s:
                            self.session.idle()
                        continue
                    for sock_ready in readable:
                        if sock_ready is srv:
                            conn, _ = srv.accept()
                            conn.settimeout(2.0)
                            clients.append(conn)
                            continue
                        drop = False
                        try:
                            raw = recv_exact(sock_ready, REQ_STRUCT.size)
                            if raw is None or not self.handle_request(sock_ready, raw):
                                drop = True
                        except (ConnectionError, OSError):
                            drop = True
                        if drop:
                            clients.remove(sock_ready)
                            sock_ready.close()
                            served += 1
                            if not clients:
                                self.session.idle()
                    if max_clients > 0 and served >= max_clients and not clients:
                        break
            finally:
                for c in clients:
                    c.close()
                self.session.idle()
        finally:
            srv.close()
            if self.socket_path.exists():
                self.socket_path.unlink()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", type=Path, default=Path(DEFAULT_SOCKET))
    parser.add_argument("--kernel", type=Path, default=None, help="precompiled vr_s2d_u8.bin")
    parser.add_argument("--weights", type=Path, default=None, help="55,296-byte weight blob")
    parser.add_argument("--claim-timeout-ms", type=float, default=1.2)
    parser.add_argument("--idle-timeout-ms", type=float, default=500.0)
    parser.add_argument("--max-clients", type=int, default=0)
    parser.add_argument("--simulate-busy-every", type=int, default=0)
    parser.add_argument("--mock", action="store_true", help="use in-memory mock session (no hardware)")
    parser.add_argument("--run-on-device", action="store_true")
    args = parser.parse_args(argv)

    if not args.mock and not args.run_on_device:
        print("sf_vr_cdspd: pass --run-on-device (for CDSP hardware) or --mock", file=sys.stderr)
        return 2

    try:
        weights = vk.make_default_weights()
        if args.mock:
            session = _MockVrSession(weights)
        else:
            status = cdsp.probe(require_qcom=True, require_hmx_mem=True)
            if status:
                return status
            os.environ.setdefault("FNPU_HMX_MHZ", "499.2")
            os.environ.setdefault("FNPU_AXI_MHZ", "748.8")
            image = args.kernel.read_bytes() if args.kernel is not None else vk.compile_vr_kernel()
            w_blob = args.weights.read_bytes() if args.weights is not None else vk.pack_vr_weights(weights)
            session = vk.VrCdspSession(
                image, w_blob, claim_timeout=max(0.0005, args.claim_timeout_ms / 1000.0)
            )
            session.open()

        daemon = VrCdspDaemon(
            session,
            args.socket,
            idle_timeout_s=max(0.05, args.idle_timeout_ms / 1000.0),
            simulate_busy_every=args.simulate_busy_every,
        )

        def _stop(_sig, _frame):
            daemon.running = False

        signal.signal(signal.SIGINT, _stop)
        signal.signal(signal.SIGTERM, _stop)
        try:
            daemon.serve(max_clients=args.max_clients)
        finally:
            session.close()
        return 0
    except Exception as error:
        print(f"sf_vr_cdspd: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
