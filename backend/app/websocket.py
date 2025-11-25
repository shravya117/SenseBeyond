from fastapi import APIRouter, WebSocket, WebSocketDisconnect
import asyncio
import json

router = APIRouter()

prediction_clients = set()

@router.websocket("/ws/predictions")
async def ws_predictions(ws: WebSocket):
    await ws.accept()
    prediction_clients.add(ws)
    try:
        while True:
            await ws.receive_text()  # ignore incoming (keep alive)
    except WebSocketDisconnect:
        prediction_clients.remove(ws)

async def broadcast_prediction(payload: dict):
    msg = json.dumps(payload)
    dead = []
    for ws in prediction_clients:
        try:
            await ws.send_text(msg)
        except:
            dead.append(ws)
    for ws in dead:
        prediction_clients.remove(ws)
