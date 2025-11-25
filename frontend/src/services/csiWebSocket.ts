// src/services/csiWebSocket.ts
import { useAppStore } from "@/store/useAppStore";

const CSI_WS_URL = import.meta.env.VITE_CSI_WS_URL ?? "ws://localhost:9001";

let csiSocket: WebSocket | null = null;
// reconnect timer id (so we can cancel on manual disconnect)
let reconnectTimer: number | null = null;
let reconnectAttempts = 0;
// whether disconnect() was requested by code (so we don't auto-reconnect)
let manualClose = false;

const MAX_RECONNECT_DELAY_MS = 30_000;
const INITIAL_RECONNECT_DELAY_MS = 1000;

function backoffDelay(attempt: number) {
  const jitter = Math.random() * 300;
  const delay = Math.min(MAX_RECONNECT_DELAY_MS, INITIAL_RECONNECT_DELAY_MS * 2 ** Math.min(attempt, 6));
  return Math.floor(delay + jitter);
}

/**
 * Establish CSI websocket connection; idempotent (won't open multiple sockets).
 */
export function connectCsiWebSocket(): void {
  // Don't attempt a new connection if we have an active socket
  if (csiSocket && (csiSocket.readyState === WebSocket.OPEN || csiSocket.readyState === WebSocket.CONNECTING)) {
    // already connecting/open
    return;
  }

  // if a manual close happened recently, clear that flag (we're intentionally reconnecting)
  manualClose = false;

  const addCsiFrame = useAppStore.getState().addCsiFrame;

  try {
    const ws = new WebSocket(CSI_WS_URL);
    csiSocket = ws;

    console.debug("[CSI] attempting WebSocket ->", CSI_WS_URL);

    ws.onopen = () => {
      // guard: if socket has been replaced meanwhile, ignore
      if (csiSocket !== ws) return;
      console.info("[CSI] WebSocket connected →", CSI_WS_URL);
      reconnectAttempts = 0;
      if (reconnectTimer) {
        clearTimeout(reconnectTimer);
        reconnectTimer = null;
      }
    };

    ws.onclose = (ev: CloseEvent) => {
      // guard: only act for the socket we created
      if (csiSocket !== ws) return;

      // reset socket reference (we're disconnected)
      csiSocket = null;

      console.warn("[CSI] WebSocket disconnected", {
        code: ev.code,
        reason: ev.reason,
        wasClean: ev.wasClean,
      });

      // If this was a manual close (component unmount or explicit disconnect), don't reconnect.
      if (manualClose) {
        manualClose = false;
        return;
      }

      // schedule reconnect with backoff
      reconnectAttempts += 1;
      const delay = backoffDelay(reconnectAttempts);
      console.info(`[CSI] scheduling reconnect in ${delay}ms (attempt ${reconnectAttempts})`);
      reconnectTimer = window.setTimeout(() => {
        reconnectTimer = null;
        connectCsiWebSocket();
      }, delay);
    };

    ws.onerror = (err) => {
      // Note: browser doesn't give a lot of detail here
      console.error("[CSI] WebSocket error", err);
      // leave onclose to handle reconnect; don't call close() here (it may cause double-close logs)
    };

    ws.onmessage = (event) => {
      try {
        const payload = JSON.parse(event.data);
        addCsiFrame(payload);
      } catch (e) {
        console.error("[CSI] Failed to parse CSI frame:", e);
      }
    };
  } catch (err) {
    console.error("[CSI] Failed to create WebSocket:", err);
    // try to reconnect after a delay if socket creation itself failed
    reconnectAttempts += 1;
    const delay = backoffDelay(reconnectAttempts);
    if (reconnectTimer) clearTimeout(reconnectTimer);
    reconnectTimer = window.setTimeout(() => {
      reconnectTimer = null;
      connectCsiWebSocket();
    }, delay);
  }
}

/**
 * Close the socket and prevent auto-reconnect.
 * This is safe to call during a CONNECTING state; if we call close() while CONNECTING,
 * we wait until open then close immediately to avoid "closed before connection" warnings.
 */
export function disconnectCsiWebSocket(): void {
  if (!csiSocket) {
    // nothing to do, but cancel pending reconnect attempts
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
    }
    manualClose = false;
    return;
  }

  manualClose = true;

  const sock = csiSocket;

  // If socket is still connecting, schedule close on open to avoid warnings.
  if (sock.readyState === WebSocket.CONNECTING) {
    const onOpenThenClose = () => {
      try {
        sock.close();
      } catch (e) {
        /* ignore */
      } finally {
        sock.removeEventListener("open", onOpenThenClose);
      }
    };
    sock.addEventListener("open", onOpenThenClose, { once: true });
    // Also attempt immediate close (some browsers will let you close a CONNECTING socket)
    try {
      sock.close();
    } catch {
      // ignore
    }
  } else {
    try {
      sock.close();
    } catch (e) {
      console.warn("[CSI] close() threw:", e);
    }
  }

  csiSocket = null;

  // cancel reconnect timer if any
  if (reconnectTimer) {
    clearTimeout(reconnectTimer);
    reconnectTimer = null;
  }
  reconnectAttempts = 0;

  console.debug("[CSI] WebSocket closing…");
}
