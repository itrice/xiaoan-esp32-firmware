"""Minimal fake device: send a text and report TTS sentences + audio frames."""
import asyncio, json, sys, uuid, time
import websockets

URL = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:8000/xiaozhi/v1/"
TEXT = sys.argv[2] if len(sys.argv) > 2 else "播放卓玛"
WAIT = float(sys.argv[3]) if len(sys.argv) > 3 else 15.0


async def main():
    headers = {"Device-Id": "02:00:00:00:00:77", "Client-Id": uuid.uuid4().hex,
               "Authorization": "Bearer test"}
    async with websockets.connect(URL, additional_headers=headers) as ws:
        await ws.send(json.dumps({
            "type": "hello", "version": 1, "transport": "websocket",
            "audio_params": {"format": "opus", "sample_rate": 24000, "channels": 1,
                             "frame_duration": 60},
            "features": {"mcp": True},
        }))
        await asyncio.sleep(1.0)
        print(">>>", TEXT)
        await ws.send(json.dumps({"type": "listen", "state": "detect", "text": TEXT}))
        frames = 0
        bytes_ = 0
        sentences = []
        states = []
        end = time.time() + WAIT
        while time.time() < end:
            try:
                msg = await asyncio.wait_for(ws.recv(), timeout=1.0)
            except asyncio.TimeoutError:
                continue
            if isinstance(msg, bytes):
                frames += 1
                bytes_ += len(msg)
                continue
            data = json.loads(msg)
            if data.get("type") == "tts":
                states.append(data.get("state"))
                if data.get("state") == "sentence_start":
                    sentences.append(data.get("text"))
                elif data.get("state") == "stop":
                    break
            elif data.get("type") == "stt":
                print("<<< stt:", data.get("text"))
            elif data.get("type") == "mcp":
                payload = data.get("payload", {})
                method = payload.get("method")
                if method == "tools/list":
                    names = [t["name"] for t in payload.get("params", {}).get("tools", [])]
                    print("<<< tools:", [n for n in names if "music" in n])
                    await ws.send(json.dumps({"type": "mcp", "payload": {
                        "jsonrpc": "2.0", "id": payload.get("id"),
                        "result": {"tools": []}}}))
                elif method == "initialize":
                    await ws.send(json.dumps({"type": "mcp", "payload": {
                        "jsonrpc": "2.0", "id": payload.get("id"),
                        "result": {"protocolVersion": "2024-11-05", "capabilities": {},
                                   "serverInfo": {"name": "fake", "version": "1"}}}}))
                elif method == "tools/call":
                    name = payload.get("params", {}).get("name")
                    print("<<< mcp call:", name)
                    await ws.send(json.dumps({"type": "mcp", "payload": {
                        "jsonrpc": "2.0", "id": payload.get("id"),
                        "result": {"content": [{"type": "text", "text": "ok"}]}}}))
        print("sentences:", sentences)
        print("states:", states)
        print("audio frames:", frames, "bytes:", bytes_, "playtime:", round(frames * 0.06, 1), "s")


asyncio.run(main())
