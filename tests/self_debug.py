"""Drive the MCP server over stdio to debug a build of its own executable."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import queue
import socket
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
HELLO = {
    "jsonrpc": "2.0", "id": 1, "method": "initialize",
    "params": {"protocolVersion": "2025-11-25", "capabilities": {},
               "clientInfo": {"name": "self-debug", "version": "1.0"}},
}
READY = {"jsonrpc": "2.0", "method": "notifications/initialized"}


def encode(message):
    return (json.dumps(message, separators=(",", ":")) + "\n").encode("utf-8")


def source_line(path, marker):
    matches = [i for i, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1)
               if marker in line]
    assert len(matches) == 1, (path, marker, matches)
    return matches[0]


def unused_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def eventually(predicate, seconds=3):
    end = time.monotonic() + seconds
    while not predicate():
        assert time.monotonic() < end, "Timed out waiting for a state change"
        time.sleep(0.05)


class Client:
    def __init__(self, command):
        self.process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                        creationflags=subprocess.CREATE_NO_WINDOW)
        self.lines = queue.Queue()
        self.serial = 1
        threading.Thread(target=self.read_stdout, daemon=True).start()

    def read_stdout(self):
        for line in self.process.stdout:
            self.lines.put(line)
        self.lines.put(None)

    def send(self, message):
        self.process.stdin.write(encode(message))
        self.process.stdin.flush()

    def receive(self):
        line = self.lines.get(timeout=25)
        assert line, f"MCP stdout closed with process code {self.process.poll()}"
        return json.loads(line)

    def initialize(self):
        self.send(HELLO)
        reply = self.receive()
        assert reply["result"]["protocolVersion"] == "2025-11-25", reply
        self.send(READY)

    def request(self, method, params=None):
        self.serial += 1
        message = {"jsonrpc": "2.0", "id": self.serial, "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)
        reply = self.receive()
        assert reply.get("id") == self.serial and reply.get("jsonrpc") == "2.0", reply
        return reply

    def tool(self, name, expect_error=None, **arguments):
        start = time.perf_counter()
        reply = self.request("tools/call", {"name": name, "arguments": arguments})
        result = reply["result"]
        data = result["structuredContent"]
        assert json.loads(result["content"][0]["text"]) == data, result
        if expect_error:
            assert result["isError"] and data["code"] == expect_error, (name, data)
        else:
            assert not result["isError"], (name, data)
        milliseconds = round((time.perf_counter() - start) * 1000)
        return data, milliseconds

    def close(self):
        self.process.stdin.close()
        try:
            self.process.wait(timeout=6)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        finally:
            diagnostics = self.process.stderr.read().decode("utf-8", errors="replace")
            self.process.stderr.close()
            self.process.stdout.close()
        assert self.process.returncode == 0, diagnostics


@contextmanager
def client_for(executable, rad, port=None):
    command = [str(executable), "--raddbg", str(rad)]
    if port is not None:
        command.extend(["--port", str(port)])
    client = Client(command)
    try:
        client.initialize()
        yield client
    finally:
        client.close()


def visible_window(pid):
    user32 = ctypes.windll.user32
    callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = [callback_type, wintypes.LPARAM]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.IsWindowVisible.argtypes = [wintypes.HWND]
    windows = []

    @callback_type
    def collect(hwnd, _):
        owner = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(owner))
        if owner.value == pid and user32.IsWindowVisible(hwnd):
            windows.append(hwnd)
        return True

    user32.EnumWindows(collect, 0)
    return bool(windows)


def observe_value(client, expression, expected, stop_id):
    samples = []
    for _ in range(5):
        result, _ = client.tool("debug_eval", expression=expression, stop_id=stop_id)
        samples.append(result["value"])
        if samples[-1] == expected:
            return samples
        time.sleep(0.07)
    raise AssertionError((expression, expected, samples))


def port_released(port):
    with socket.socket() as probe:
        probe.settimeout(0.08)
        return probe.connect_ex(("127.0.0.1", port)) != 0


def self_debug(executable, target, rad, test_gui):
    bridge_port = unused_port()
    target_port = 18731
    with tempfile.TemporaryDirectory(prefix="rad-mcp-self-test-") as directory:
        scratch = Path(directory).resolve()
        assert scratch.parent == Path(tempfile.gettempdir()).resolve()
        feed = scratch / "mcp input.jsonl"
        feed.write_bytes(encode(HELLO) + encode(READY) +
                         encode({"jsonrpc": "2.0", "id": 2, "method": "tools/list"}))

        with client_for(executable, rad, bridge_port) as owner:
            listed = owner.request("tools/list")["result"]["tools"]
            assert len(listed) == 13 and all(tool["inputSchema"]["type"] == "object"
                                           for tool in listed), listed
            assert owner.request("tools/call", {"name": "unknown"})["error"]["code"] == -32602
            owner.process.stdin.write(b"{broken\n" + b" " * (64 * 1024 + 1) + b"\n")
            owner.process.stdin.flush()
            assert owner.receive()["error"]["code"] == -32700
            assert owner.receive()["error"]["code"] == -32700
            assert owner.request("ping")["result"] == {}
            owner.tool("debug_state", expect_error="no_session")
            owner.tool("debug_run", expect_error="invalid_arguments", action="unknown")

            entry, launch_ms = owner.tool("debug_launch", program=str(target),
                                          args=["--port", str(target_port)],
                                          stdin_file=str(feed))
            assert entry["state"] == "stopped" and entry["function"] == "wmain", entry
            pid = entry["debugger_pid"]
            assert entry["ipc_addr"] == f"127.0.0.1:{bridge_port}"
            print(f"ENTRY pid={pid} port={bridge_port} wmain {launch_ms} ms")
            if test_gui:
                assert not visible_window(pid), "The managed RAD starts hidden"
                owner.tool("debug_ui", visible=True)
                eventually(lambda: visible_window(pid))
                visible, _ = owner.tool("debug_state")
                assert visible["debugger_pid"] == pid and visible["stop_id"] == entry["stop_id"]
                owner.tool("debug_ui", visible=False)
                eventually(lambda: not visible_window(pid))
                print("GUI show/hide preserved RAD PID and stop")

            with client_for(executable, rad, bridge_port) as observer:
                with socket.socket() as unrelated:
                    unrelated.bind(("127.0.0.1", 0))
                    unrelated.listen()
                    observer.tool("debug_connect", expect_error="unexpected_listener",
                                  port=unrelated.getsockname()[1])
                observer.tool("debug_launch", expect_error="port_in_use", program=str(target))
                seen, _ = observer.tool("debug_connect", port=bridge_port)
                assert seen["debugger_pid"] == pid and not seen["control"], seen
                observer.tool("debug_run", expect_error="read_only", action="continue")
                observer.tool("debug_close")
                assert owner.tool("debug_state")[0]["stop_id"] == entry["stop_id"]
                seen, _ = observer.tool("debug_connect", port=bridge_port, control=True)
                assert seen["ownership"] == "connected" and seen["control"], seen
                observer.tool("debug_run", expect_error="requires_managed_session", action="restart")
                observer.tool("debug_close")
            print("SESSION endpoint identity, occupied port, read-only observer and borrowed close verified")

            main = ROOT / "src" / "main.c"
            options_line = source_line(main, "if (!options(argc, argv, &server.rad))")
            options_bp, _ = owner.tool("debug_set_breakpoint", file=str(main), line=options_line)
            start, _ = owner.tool("debug_run", action="continue")
            assert start["source"]["line"] == options_line, start
            inside, _ = owner.tool("debug_run", action="step_into")
            assert inside["function"] == "options", inside
            owner.tool("debug_remove_breakpoint", id=options_bp["breakpoint_id"])

            port_line = source_line(main, "*port = (uint16_t)value;")
            stopped, continue_ms = owner.tool("debug_run", action="run_to_line", file=str(main), line=port_line)
            assert stopped["function"] == "parse_port" and stopped["source"]["line"] == port_line, stopped
            bp, _ = owner.tool("debug_set_breakpoint", file=str(main), line=port_line)
            breakpoints, _ = owner.tool("debug_list", section="breakpoints")
            assert breakpoints["items"] == [{"file": main.as_posix(), "line": port_line}], breakpoints

            stop = stopped["stop_id"]
            threads, _ = owner.tool("debug_list", section="threads")
            thread = next(t for t in threads["items"] if t["name"] == "main_thread")
            assert thread["id"] > 0 and int(thread["ip"], 16) > 0, thread
            owner.tool("debug_stack", expect_error="unknown_thread", stop_id=stop,
                       thread_index=threads["total"])
            mods, _ = owner.tool("debug_list", section="modules", limit=1)
            assert mods["next_offset"] == 1 and mods["total"] > 1, mods
            image = mods["items"][0]
            assert Path(image["path"]) == target and int(image["base"], 16) < int(image["end"], 16), image
            next_module, _ = owner.tool("debug_list", section="modules", offset=1, limit=1)
            assert next_module["items"][0]["path"] != image["path"], next_module
            stack, _ = owner.tool("debug_stack", stop_id=stop, thread_index=thread["index"], limit=3)
            assert stack["next_offset"] == 3 and stack["stop_id"] == stop, stack
            frames = stack["frames"]
            assert all(name in frame["function"] for name, frame in
                       zip(("parse_port", "options", "wmain"), frames, strict=True)), stack
            other_threads = [t for t in threads["items"] if t["id"] != thread["id"] and int(t["ip"], 16)]
            if other_threads:
                other, _ = owner.tool("debug_stack", stop_id=stop, limit=1,
                                      thread_index=other_threads[0]["index"])
                assert other["frames"][0]["address"] != frames[0]["address"], other
            remaining, _ = owner.tool("debug_stack", stop_id=stop, offset=3, limit=1)
            assert remaining["frames"][0]["index"] == 3, remaining
            owner.tool("debug_select_frame", expect_error="frame_mismatch", unwind_count=1,
                       expected_address=frames[0]["address"], stop_id=stop)
            caller, _ = owner.tool("debug_select_frame", unwind_count=1,
                                   expected_address=frames[1]["address"], stop_id=stop)
            assert caller["address"] == frames[1]["address"] and caller["stop_id"] == stop, caller
            argc, _ = owner.tool("debug_eval", expression="argc", stop_id=stop)
            assert argc["value"] == "3", argc
            owner.tool("debug_select_frame", unwind_count=0, expected_address=frames[0]["address"], stop_id=stop)
            observe_value(owner, "value", str(target_port), stop)
            batch, _ = owner.tool("debug_eval_many", stop_id=stop,
                                  expressions=["value", "unknown_self_test_identifier", "value - 1", "108 / 2",
                                               "(text + 3) - text", "(text + 3) - &text[0]"])
            assert batch["values"][0]["value"] == str(target_port), batch
            assert batch["values"][1]["code"] == "eval_diagnostic", batch
            assert [row["value"] for row in batch["values"][2:]] == [str(target_port - 1), "54", "3", "3"], batch
            assert "changed_indices" not in batch, batch
            resampled, _ = owner.tool("debug_eval_many", expressions=["108 / 2"], stop_id=stop, resample=True)
            assert resampled["changed_indices"] == [] and resampled["values"][0]["value"] == "54", resampled
            assert resampled["freshness"] == "rad_cache", resampled
            owner.tool("debug_eval_many", expect_error="invalid_arguments", expressions=[])
            print("INSPECTION paged threads, modules, breakpoints and stack, caller frame, batch diagnostics")

            value, eval_ms = owner.tool("debug_eval", expression="value", stop_id=stop)
            assert value["value"] == str(target_port), value
            before = observe_value(owner, "*port", "0", stop)
            print(f"RAD cache before assignment: {before}")
            print(f"BREAK parse_port:{port_line} value={value['value']} continue={continue_ms} ms eval={eval_ms} ms")

            step, step_ms = owner.tool("debug_run", action="step_over")
            assert step["source"]["line"] > port_line and step["stop_id"] != stopped["stop_id"], step
            owner.tool("debug_eval", expect_error="stale_stop", expression="*port",
                       stop_id=stop)
            owner.tool("debug_eval_many", expect_error="stale_stop", expressions=["*port"], stop_id=stop,
                       resample=True)
            owner.tool("debug_eval", expect_error="bad_expression", expression="value;continue")
            owner.tool("debug_eval", expect_error="eval_diagnostic",
                       expression="unknown_self_test_identifier")
            samples = observe_value(owner, "*port", str(target_port), step["stop_id"])
            print(f"STEP source={step['source']['line']} eval resamples={samples} {step_ms} ms")
            owner.tool("debug_remove_breakpoint", id=bp["breakpoint_id"])
            outside, _ = owner.tool("debug_run", action="step_out")
            assert outside["function"] == "options", outside

            address_bp, _ = owner.tool("debug_set_breakpoint", address=frames[2]["address"])
            configured, _ = owner.tool("debug_list", section="breakpoints")
            assert configured["items"] == [{"expression": frames[2]["address"]}], configured
            at_address, _ = owner.tool("debug_run", action="continue")
            assert at_address["function"] == "wmain" and "breakpoint" in at_address["reason"], at_address
            owner.tool("debug_remove_breakpoint", id=address_bp["breakpoint_id"])

            dispatcher = ROOT / "src" / "mcp.c"
            request_line = source_line(dispatcher, "if (!input) {")
            request_bp, _ = owner.tool("debug_set_breakpoint", file=str(dispatcher), line=request_line)
            stopped, _ = owner.tool("debug_run", action="continue")
            assert stopped["function"] == "mcp_request" and stopped["source"]["line"] == request_line, stopped
            length_samples = observe_value(owner, "length", str(len(encode(HELLO)) - 1), stopped["stop_id"])
            owner.tool("debug_remove_breakpoint", id=request_bp["breakpoint_id"])
            exited, _ = owner.tool("debug_run", action="continue")
            assert exited["state"] == "exited", exited
            owner.tool("debug_eval", expect_error="target_not_paused", expression="length")
            owner.tool("debug_close")
            eventually(lambda: port_released(bridge_port))
            print(f"DISPATCH mcp_request:{request_line} length samples={length_samples} and normal target exit")

            again, _ = owner.tool("debug_launch", program=str(target))
            assert again["state"] == "stopped", again
            for action in ("step_into_inst", "step_over_inst"):
                stepped, _ = owner.tool("debug_run", action=action)
                assert stepped["state"] == "stopped" and stepped["stop_id"] != again["stop_id"], stepped
                again = stepped
            running, _ = owner.tool("debug_run", action="continue", wait_ms=200)
            assert running.get("timed_out") and running["state"] == "running", running
            owner.tool("debug_eval", expect_error="target_not_paused", expression="argc")
            paused, _ = owner.tool("debug_run", action="pause")
            assert paused["state"] == "stopped", paused
            old_threads, _ = owner.tool("debug_list", section="threads")
            old_ids = {t["id"] for t in old_threads["items"]}
            restarted, _ = owner.tool("debug_run", action="restart", wait_ms=800)
            assert restarted["debugger_pid"] == paused["debugger_pid"], restarted

            def new_main_thread():
                new_threads, _ = owner.tool("debug_list", section="threads")
                return any(t["name"] == "main_thread" and t["id"] not in old_ids for t in new_threads["items"])

            eventually(new_main_thread)
            print("EXECUTION address breakpoint, instruction stepping, pause and managed restart verified")
        eventually(lambda: port_released(bridge_port))
        print("CLEANUP EOF released the managed RAD listener")


def parallel_sessions(executable, target, rad):
    with client_for(executable, rad) as first, client_for(executable, rad) as second:
        with ThreadPoolExecutor(max_workers=2) as pool:
            launches = [
                pool.submit(client.tool, "debug_launch", program=str(target))
                for client in (first, second)
            ]
            a, b = [future.result()[0] for future in launches]

        assert a["state"] == b["state"] == "stopped", (a, b)
        port_a, port_b = [int(state["ipc_addr"].rsplit(":", 1)[1]) for state in (a, b)]
        assert port_a > 0 and port_b > 0 and port_a != port_b, (a, b)
        assert a["debugger_pid"] != b["debugger_pid"], (a, b)

        first.tool("debug_close")
        eventually(lambda: port_released(port_a))
        remaining, _ = second.tool("debug_state")
        assert remaining["stop_id"] == b["stop_id"] and remaining["ipc_addr"] == b["ipc_addr"], remaining
        print(f"PARALLEL distinct RAD PIDs and ports. Closing {port_a} left {port_b} active.")
    eventually(lambda: port_released(port_b))
    print("PARALLEL EOF released the second RAD listener")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, default=ROOT / "build" / "raddbg-mcp.exe")
    parser.add_argument("--target", type=Path, help="Debug-built test target (defaults to --exe)")
    parser.add_argument("--rad", type=Path, default=Path(r"D:\code\raddebugger\raddbg.exe"))
    parser.add_argument("--gui", action="store_true", help="Verify the actual Windows window appears and hides")
    options = parser.parse_args()
    executable = options.exe.resolve(strict=True)
    target = (options.target or executable).resolve(strict=True)
    rad = options.rad.resolve(strict=True)
    self_debug(executable, target, rad, options.gui)
    parallel_sessions(executable, target, rad)
