"""OmaImage's bridge to a stable-diffusion.cpp image server.

Replaces the Omarchy-specific mediation (omarchy CLI, Podman containers,
local key file) with the server the user configures: a remote sd.cpp URL
with an optional bearer token, or a local sd-server the bridge starts and
stops itself. Both speak the native /sdcpp/v1 API.

Server configuration lives in QSettings (written by the editor) and is
handed to the bridge as a private .server.json in the job folder:
  assist/server/url     e.g. http://192.168.1.10:8080  (empty = local only)
  assist/server/token   optional bearer token
  assist/server/local   true to allow starting a local sd-server
  assist/server/command local sd-server executable (defaults to sd-server on PATH)
  assist/server/models  local model directory (recipes + weights)

User text and images never travel in command arguments, diagnostics or
model-list responses.
"""
import base64
import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.parse
from pathlib import Path

LIMIT = 24 * 1024 * 1024
cancelled = False
CONFIG = Path(".server.json")


class Failure(Exception):
    pass


def notify(**values):
    try:
        print(json.dumps(values), flush=True)
    except BrokenPipeError:
        # The editor may exit while an interrupted job is draining.
        stop()


def config():
    """The server configuration the editor wrote for this job."""
    try:
        info = json.loads(CONFIG.read_text(encoding="utf8"))
    except (OSError, ValueError):
        info = {}
    if not isinstance(info, dict):
        info = {}
    url = info.get("url")
    if url is not None:
        if not isinstance(url, str):
            raise Failure("Check the image server address in Preferences.")
        # An empty address means "no remote server" (local mode is allowed).
        # A trailing slash from the editor is harmless; only one is allowed.
        if url and url.endswith("/") and not url.endswith("//"):
            url = url[:-1]
        if url and not re.fullmatch(r"https?://[A-Za-z0-9.\-]+(:\d+)?", url):
            raise Failure("Check the image server address in Preferences.")
        parsed = urllib.parse.urlparse(url)
        if url and not parsed.hostname:
            raise Failure("The image server address must be a host and port only.")
    token = info.get("token")
    if token is not None and (not isinstance(token, str) or not token.isprintable() or len(token) > 4096):
        raise Failure("Check the image server token.")
    command = info.get("command") or ""
    if command and (not isinstance(command, str) or len(command) > 4096):
        raise Failure("Check the local server command in Preferences.")
    models = info.get("models") or ""
    if models and (not isinstance(models, str) or len(models) > 4096):
        raise Failure("Check the local model directory in Preferences.")
    return {"url": url or "", "token": token or "", "local": bool(info.get("local")),
            "command": command, "models": models}


def request(host, port, path, key=None, body=None, timeout=15, scheme="http"):
    # Fixed numeric host. No system proxies, redirects, poll URLs or
    # credentials returned by a service are used.
    conn_cls = http.client.HTTPSConnection if scheme == "https" else http.client.HTTPConnection
    conn = conn_cls(host, port, timeout=timeout)
    headers = {"Content-Type": "application/json"}
    if key:
        headers["Authorization"] = "Bearer " + key
    try:
        conn.request("GET" if body is None else "POST", "/sdcpp/v1/" + path,
                     None if body is None else json.dumps(body).encode(), headers)
        response = conn.getresponse()
        payload = response.read(LIMIT + 1)
        if len(payload) > LIMIT:
            raise Failure("The image server returned an oversized result.")
        if response.status in (401, 403):
            raise Failure("The image server rejected the token. Check Preferences.")
        if response.status == 429:
            raise Failure("The image server is busy. Try again shortly.")
        if response.status not in (200, 202):
            raise Failure(f"The image server rejected the request (HTTP {response.status}).")
        return json.loads(payload)
    except (OSError, http.client.HTTPException, ValueError) as exc:
        raise Failure("Cannot reach the image server. Check the address in Preferences.") from exc
    finally:
        conn.close()


def endpoint(cfg):
    """(scheme, host, port) of the configured server, or None."""
    if not cfg["url"]:
        return None
    parsed = urllib.parse.urlparse(cfg["url"])
    port = parsed.port or (443 if parsed.scheme == "https" else 80)
    if not 1 <= port <= 65535:
        raise Failure("Check the image server port in Preferences.")
    return parsed.scheme, parsed.hostname, port


def server_call(cfg, path, body=None, timeout=15):
    target = endpoint(cfg)
    if target is None:
        raise Failure("No image server is configured. Check Preferences.")
    scheme, host, port = target
    return request(host, port, path, cfg["token"], body, timeout, scheme)


# ---- Local sd-server fallback ------------------------------------------------

class LocalServer:
    """Starts sd-server on an ephemeral loopback port and stops it after."""

    def __init__(self, cfg):
        self.cfg = cfg
        self.process = None
        self.port = 0

    def __enter__(self):
        command = self.cfg["command"] or shutil.which("sd-server") or shutil.which("sd-server.exe")
        if not command:
            raise Failure("No image server is configured and no local sd-server was found. "
                          "Install stable-diffusion.cpp or set a server address in Preferences.")
        model_dir = Path(self.cfg["models"]) if self.cfg["models"] else Path()
        if not self.cfg["models"] or not model_dir.is_dir():
            raise Failure("The local model directory is not set. Check Preferences.")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        try:
            self.process = subprocess.Popen(
                [command, "--host", "127.0.0.1", "--port", str(self.port),
                 "--model-dir", str(model_dir)],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except OSError:
            raise Failure("Cannot start the local image server. Check the command in Preferences.")
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise Failure("The local image server exited during start-up. "
                              "Check its console and the model directory.")
            try:
                request("127.0.0.1", self.port, "models/status", timeout=3)
                return self
            except Failure:
                time.sleep(0.5)
        self.stop()
        raise Failure("The local image server did not become ready. Check the model directory.")

    def __exit__(self, *_):
        self.stop()

    def stop(self):
        if self.process is None or self.process.poll() is not None:
            return
        self.process.terminate()
        try:
            self.process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=5)


# ---- Catalog ----------------------------------------------------------------

def recipes(cfg):
    """Image recipes the configured server can run, in display order."""
    info = server_call(cfg, "recipes")
    if not isinstance(info, dict):
        raise Failure("The image server returned an unexpected recipe list.")
    result = []
    for row in info.get("recipes") or []:
        if not isinstance(row, dict):
            continue
        ident = row.get("id", "")
        if not isinstance(ident, str) or not re.fullmatch(r"[a-z0-9][a-z0-9._-]{0,120}", ident):
            continue
        features = row.get("features") if isinstance(row.get("features"), list) else []
        disabled = row.get("disabled_features") if isinstance(row.get("disabled_features"), list) else []
        edit = "img2img" in features and "mask_image" not in disabled
        result.append(dict(id=ident, name=str(row.get("name") or ident)[:100], edit=edit,
                           installed=bool(row.get("ready")), vulkan=False,
                           best=bool(row.get("recommended")), active=False,
                           gib=round(float(row.get("size_gib") or 0), 1)))
    if not result:
        return []
    try:
        status = server_call(cfg, "models/status")
    except Failure:
        status = {}
    current = status.get("recipe") if isinstance(status, dict) else None
    ident = current.get("id") if isinstance(current, dict) else ""
    for row in result:
        if row["id"] == ident:
            row["active"] = True
            row["installed"] = True
    return sorted(result, key=lambda m: (not m["installed"], not m["active"], not m["best"], m["name"]))


def catalog(cfg):
    return recipes(cfg)


def lookup(cfg, ident):
    for row in recipes(cfg):
        if row["id"] == ident:
            return row
    raise Failure("This image model is unavailable on the configured server. Refresh the model list.")


# ---- Generation -------------------------------------------------------------

def picture(name):
    return base64.b64encode(Path(name).read_bytes()).decode("ascii")


def parameters(job):
    action = job["operation"]
    body = dict(width=job["width"], height=job["height"], seed=job["seed"], batch_count=1,
                prompt=job["prompt"], output_format="png", embed_image_metadata=False,
                model={"recipe": job["recipe"]})
    if action in ("extend", "edit"):
        body["ref_images"] = [picture("source.png")]
        if action == "extend" or job["selection"]:
            body.update(init_image=picture("context.png") if action == "extend" else body["ref_images"][0],
                        mask_image=picture("mask.png"), strength=1.0)
    return body


def render(cfg, job):
    if cancelled:
        return
    reply = server_call(cfg, "img_gen", parameters(job))
    if not isinstance(reply, dict) or not re.fullmatch(r"[A-Za-z0-9_-]{1,96}", str(reply.get("id", ""))):
        raise Failure("The image server returned an invalid job.")
    path = "jobs/" + reply["id"]
    done = False
    previous = None
    try:
        while not cancelled:
            info = server_call(cfg, path)
            if not isinstance(info, dict) or info.get("id") != reply["id"]:
                raise Failure("Unexpected image server response.")
            status = info.get("status")
            if status in ("failed", "cancelled"):
                done = True
                raise Failure("Generation stopped. Check the server log or try another model.")
            if status == "completed":
                done = True
                images = (info.get("result") or {}).get("images") or []
                if not images or not isinstance(images[0], dict) or "b64_json" not in images[0]:
                    raise Failure("The image server returned no image.")
                Path("result.png").write_bytes(base64.b64decode(images[0]["b64_json"], validate=True))
                return
            progress = info.get("progress") if isinstance(info.get("progress"), dict) else {}
            stage = progress.get("stage", status)
            message = {"queued": "Waiting for the server\u2026", "conditioning": "Reading the prompt\u2026",
                       "vae_encode": "Reading the image\u2026", "vae_decode": "Decoding the image\u2026",
                       "encoding": "Finishing preview\u2026"}.get(stage, "Generating\u2026")
            if stage == "sampling" and progress.get("total"):
                message = "Generating \u00b7 step %d of %d" % (progress.get("completed") or 0, progress["total"])
            if message != previous:
                notify(progress=message)
                previous = message
            time.sleep(0.3)
    finally:
        if not done:
            # A running job acknowledges cancellation before the server has
            # reached a sampling checkpoint. Keep the hold until it drains.
            try:
                server_call(cfg, path + "/cancel", {}, timeout=10)
            except Failure:
                pass
            limit = time.monotonic() + 90
            while time.monotonic() < limit:
                try:
                    state = server_call(cfg, path, timeout=5).get("status")
                except (Failure, AttributeError):
                    break
                if state in ("completed", "cancelled", "failed"):
                    break
                time.sleep(0.25)


def generate(cfg, job):
    recipe = lookup(cfg, job["recipe"])
    if job["operation"] != "generate" and not recipe["edit"]:
        raise Failure("Choose a model with image editing support.")
    if cancelled:
        return
    render(cfg, job)


def stop(*_):
    global cancelled
    cancelled = True


def main():
    cfg = config()
    arguments = sys.argv[1:]
    if arguments == ["list"]:
        notify(models=catalog(cfg))
    elif len(arguments) == 3 and arguments[0] == "verify":
        notify(models=[lookup(cfg, arguments[2])])
    elif len(arguments) == 3 and arguments[0] == "install":
        # Model files are the server's own concern (its model directory);
        # the bridge only reports the catalog state.
        recipe = next((m for m in catalog(cfg) if m["id"] == arguments[2]), None)
        if recipe is None:
            raise Failure("This image model is unavailable. Refresh the model list.")
        notify(models=catalog(cfg),
               message="The server manages its own model files. Refresh to check availability.")
    elif arguments == ["generate"]:
        signal.signal(signal.SIGTERM, stop)
        if hasattr(signal, "SIGBREAK"):
            signal.signal(signal.SIGBREAK, stop)
        job = json.loads(Path("request.json").read_text(encoding="utf8"))
        if not isinstance(job, dict):
            raise Failure("The image request is invalid.")
        if cfg["url"]:
            generate(cfg, job)
        elif cfg["local"]:
            with LocalServer(cfg) as server:
                generate({"url": f"http://127.0.0.1:{server.port}", "token": "",
                          "local": False, "command": "", "models": ""}, job)
        else:
            raise Failure("No image server is configured. Check Preferences.")
    else:
        raise Failure("Unknown image task.")


if __name__ == "__main__":
    try:
        main()
    except Failure as error:
        notify(error=str(error))
        sys.exit(1)
    except (OSError, ValueError, TypeError, KeyError, AttributeError, IndexError,
            http.client.HTTPException, subprocess.SubprocessError):
        notify(error="Could not read an image server response. Check Preferences and try again.")
        sys.exit(1)