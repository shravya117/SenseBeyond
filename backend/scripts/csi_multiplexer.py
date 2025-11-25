#!/usr/bin/env python
"""
csi_multiplexer.py
Reads serial from ESP32 receiver, posts sanitized CSI JSON to backend /csi
and broadcasts the raw CSI JSON to websocket clients for frontend live updates.

Usage:
  python csi_multiplexer.py --port COM5 --baud 115200 --backend http://127.0.0.1:8000 --ws-host 0.0.0.0 --ws-port 9001
"""

from __future__ import annotations
import argparse
import asyncio
import json
import logging
import math
import os
import sys
import time
from typing import Optional, Set, Any, Dict

import httpx
import serial
import serial.threaded
import websockets
from websockets.server import serve


DEFAULT_PREFIX = "CSI_JSON:"


def parse_args(argv: Optional[list[str]] = None) -> argparse.Namespace:
    p = argparse.ArgumentParser()
    p.add_argument("--port", default=os.getenv("CSI_SERIAL_PORT", "COM5"))
    p.add_argument("--baud", type=int, default=int(os.getenv("CSI_SERIAL_BAUD", "115200")))
    p.add_argument("--backend", default=os.getenv("SENSEBEYOND_BACKEND_URL", "http://127.0.0.1:8000"))
    p.add_argument("--ws-host", default=os.getenv("CSI_WS_HOST", "0.0.0.0"))
    p.add_argument("--ws-port", type=int, default=int(os.getenv("CSI_WS_PORT", "9001")))
    p.add_argument("--prefix", default=DEFAULT_PREFIX)
    p.add_argument("--http-retry", type=float, default=float(os.getenv("CSI_HTTP_RETRY", "0.5")))
    return p.parse_args(argv)


# ---- WebSocket broadcaster ----
class WSBroadcaster:
    def __init__(self):
        # Use websockets.WebSocketServerProtocol type from websockets package
        self.clients: Set[websockets.WebSocketServerProtocol] = set()
        self.lock = asyncio.Lock()

    async def register(self, ws: websockets.WebSocketServerProtocol):
        async with self.lock:
            self.clients.add(ws)
        logging.info("WS client connected, total=%d", len(self.clients))

    async def unregister(self, ws: websockets.WebSocketServerProtocol):
        async with self.lock:
            self.clients.discard(ws)
        logging.info("WS client disconnected, total=%d", len(self.clients))

    async def broadcast(self, message: str):
        async with self.lock:
            clients = list(self.clients)
        if not clients:
            return
        coros = [client.send(message) for client in clients]
        # run concurrently and ignore per-client failures
        await asyncio.gather(*coros, return_exceptions=True)


# ---- Serial reader thread that pushes into asyncio queue ----
class SerialReader(serial.threaded.LineReader):
    ENCODING = "utf-8"
    UNICODE_HANDLING = "replace"

    def __init__(self, out_queue: asyncio.Queue, prefix: str, loop: asyncio.AbstractEventLoop):
        super().__init__()
        self.q = out_queue
        self.prefix = prefix
        self.loop = loop

    def connection_made(self, transport):
        super().connection_made(transport)
        logging.info("Serial connected.")

    def handle_line(self, line: str):
        line = line.strip()
        if not line:
            return
        # enqueue into asyncio queue safely
        try:
            self.loop.call_soon_threadsafe(self.q.put_nowait, line)
        except Exception:
            logging.exception("Failed to enqueue serial line into asyncio queue")

    def connection_lost(self, exc):
        super().connection_lost(exc)
        logging.info("Serial connection lost: %s", exc)


async def http_post_loop(client: httpx.AsyncClient, q: asyncio.Queue, retry_delay: float):
    """Take parsed payload objects from queue and POST to backend /csi"""
    while True:
        payload = await q.get()
        if payload is None:
            break
        try:
            resp = await client.post("/csi", json=payload)
            resp.raise_for_status()
            logging.info("POST /csi ok seq=%s", payload.get("sequence_id", "<no-seq>"))
        except Exception as exc:
            logging.warning("POST /csi failed: %s", exc)
            # back off a bit on errors
            await asyncio.sleep(retry_delay)


async def ws_server_handler(ws: websockets.WebSocketServerProtocol, path: str, broadcaster: WSBroadcaster):
    await broadcaster.register(ws)
    logging.info("connection open")
    try:
        async for _ in ws:
            # we don't expect inbound messages; keep connection alive
            pass
    except websockets.exceptions.ConnectionClosedOK:
        logging.info("connection closed")
    except Exception as exc:
        logging.exception("connection handler failed")
    finally:
        await broadcaster.unregister(ws)


def sanitize_for_backend(raw_payload: Dict[str, Any]) -> Dict[str, Any]:
    """
    Convert raw payload into the format backend expects:
    - prefer a valid mac_address (source_mac fallback)
    - convert csi complex pairs [[r,i],...] into magnitudes floats [sqrt(r^2+i^2), ...]
    - preserve other scalar fields (timestamp, rssi, noise_floor, snr, sequence_id)
    """
    p: Dict[str, Any] = {}

    # mac_address: prefer "source_mac" if present and valid, else fallback to "mac_address"
    mac_candidate = raw_payload.get("source_mac") or raw_payload.get("mac_address")
    if isinstance(mac_candidate, str) and len(mac_candidate.split(":")) == 6:
        p["mac_address"] = mac_candidate
    else:
        # fallback — backend will validate
        p["mac_address"] = raw_payload.get("source_mac") or raw_payload.get("mac_address")

    # copy scalar fields
    for key in ("sequence_id", "timestamp", "rssi", "noise_floor", "snr"):
        if key in raw_payload:
            p[key] = raw_payload[key]

    # csi: convert complex pairs -> magnitudes
    raw_csi = raw_payload.get("csi")
    if isinstance(raw_csi, list):
        try:
            sanitized = []
            # raw_csi is expected: outer list (antennas/chains) -> inner list (subcarriers) -> innermost [real, imag]
            for chain in raw_csi:
                if not isinstance(chain, list):
                    continue
                chain_mags = []
                for pair in chain:
                    # if pair is [real, imag]
                    if isinstance(pair, (list, tuple)) and len(pair) >= 2:
                        try:
                            r = float(pair[0])
                            i = float(pair[1])
                            mag = math.hypot(r, i)
                            chain_mags.append(mag)
                        except Exception:
                            try:
                                chain_mags.append(float(pair))
                            except Exception:
                                chain_mags.append(0.0)
                    else:
                        # if it's a scalar value, accept as float
                        try:
                            chain_mags.append(float(pair))
                        except Exception:
                            chain_mags.append(0.0)
                sanitized.append(chain_mags)
            p["csi"] = sanitized
        except Exception:
            p["csi"] = []
    else:
        p["csi"] = []

    return p


async def processing_loop(serial_queue: asyncio.Queue, http_queue: asyncio.Queue, broadcaster: WSBroadcaster, prefix: str):
    """Process raw serial lines: parse JSON and forward to HTTP queue and broadcast to WS clients."""
    while True:
        line = await serial_queue.get()
        if line is None:
            break
        if not line.startswith(prefix):
            continue
        json_text = line[len(prefix) :]

        try:
            payload = json.loads(json_text)
        except Exception:
            logging.warning("Malformed JSON from serial (truncated): %s", json_text[:200])
            continue

        # Broadcast RAW payload (so frontend sees exact original)
        try:
            await broadcaster.broadcast(json.dumps(payload))
        except Exception as exc:
            logging.debug("WS broadcast error: %s", exc)

        # Sanitize a COPY for the backend and enqueue for HTTP posting
        try:
            payload_for_post = sanitize_for_backend(payload)
            await http_queue.put(payload_for_post)
        except Exception:
            logging.exception("Failed to prepare payload for backend post")


async def main_async(args):
    serial_queue: asyncio.Queue = asyncio.Queue()
    http_queue: asyncio.Queue = asyncio.Queue()
    broadcaster = WSBroadcaster()

    # start ws server (correct handler signature)
    ws_server = await serve(
        lambda ws, path: ws_server_handler(ws, path, broadcaster),
        args.ws_host,
        args.ws_port,
    )
    logging.info("WebSocket server listening at ws://%s:%d", args.ws_host, args.ws_port)

    # start httpx async client
    async with httpx.AsyncClient(base_url=args.backend, timeout=10.0) as http_client:
        # start http posting task
        http_task = asyncio.create_task(http_post_loop(http_client, http_queue, args.http_retry))
        # start serial processing task
        process_task = asyncio.create_task(processing_loop(serial_queue, http_queue, broadcaster, args.prefix))

        # capture the running loop and pass it into serial reader
        loop = asyncio.get_running_loop()

        # start serial reader in thread with serial.threaded.ReaderThread
        def serial_thread():
            try:
                with serial.Serial(args.port, args.baud, timeout=1) as ser:
                    with serial.threaded.ReaderThread(ser, lambda: SerialReader(serial_queue, args.prefix, loop)):
                        # ReaderThread runs until serial closed
                        while True:
                            time.sleep(0.1)
            except Exception as exc:
                logging.exception("Serial thread exception: %s", exc)

        # run serial reader in executor so it doesn't block the asyncio event loop
        serial_future = asyncio.get_running_loop().run_in_executor(None, serial_thread)

        logging.info("Serial reader started on %s @ %d", args.port, args.baud)

        # wait on the processing tasks (they run forever)
        try:
            await asyncio.gather(http_task, process_task, serial_future)
        except asyncio.CancelledError:
            pass
        finally:
            ws_server.close()
            await ws_server.wait_closed()


def main(argv: Optional[list[str]] = None) -> int:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    args = parse_args(argv)

    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        logging.info("Interrupted, exiting")
        return 0
    except Exception:
        logging.exception("Fatal error")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
