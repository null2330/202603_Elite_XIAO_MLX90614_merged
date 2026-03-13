<<<<<<< HEAD
cat > ~/teth_receiver/app.py <<'PY'
from flask import Flask, request, jsonify
from datetime import datetime
import json
import os

app = Flask(__name__)

LOG_FILE = os.path.expanduser("~/teth_receiver/received_log.jsonl")

@app.route("/ingest", methods=["POST"])
def ingest():
    data = request.get_json(silent=True)
    if data is None:
        return jsonify({"ok": False, "error": "invalid json"}), 400

    record = {
        "received_at": datetime.now().isoformat(),
        "remote_addr": request.remote_addr,
        "data": data
    }

    with open(LOG_FILE, "a", encoding="utf-8") as f:
        f.write(json.dumps(record, ensure_ascii=False) + "\n")

    print("RECEIVED:", record)
    return jsonify({"ok": True, "received": data}), 200

@app.route("/", methods=["GET"])
def root():
    return "server2 receiver alive\n", 200

if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000)
PY
=======
from flask import Flask, request, jsonify
from datetime import datetime, timezone, timedelta

app = Flask(__name__)

JST = timezone(timedelta(hours=9), name="JST")


@app.route("/ingest", methods=["POST"])
def ingest():
    if not request.is_json:
        return jsonify({
            "ok": False,
            "error": "Content-Type must be application/json"
        }), 400

    payload = request.get_json(silent=True)
    if payload is None:
        return jsonify({
            "ok": False,
            "error": "Invalid JSON"
        }), 400

    received = {
        "received_at": datetime.now(JST).isoformat(),
        "remote_addr": request.remote_addr,
        "data": payload
    }

    print("RECEIVED:", received, flush=True)

    return jsonify({
        "ok": True,
        "received": payload
    }), 200


@app.route("/", methods=["GET"])
def root():
    return "server2 receiver alive", 200


if __name__ == "__main__":
    app.run(host="0.0.0.0", port=5000, debug=False)
>>>>>>> 43f7e2c (Add JST server2 app.py for merged Elite/XIAO bridge)
