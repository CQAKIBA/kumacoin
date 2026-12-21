#!/usr/bin/env python3
"""Run local, isolated faucet smoke tests with freshly created testnet wallets.

Examples:
  python test/functional/faucet_smoke.py --node ./src/kumacoind
  python test/functional/faucet_smoke.py --legacy ./kumacoin-qt.exe
  python test/functional/faucet_smoke.py --node ./src/kumacoind --legacy ./kumacoin-qt.exe

All listeners and peer connections use loopback. Never point this script at a
live wallet or chain. A temporary data directory is allocated for each process.
"""

import argparse
import base64
from contextlib import ExitStack, closing
from decimal import Decimal
import hashlib
import http.client
import json
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import tempfile
import time


HOST = "127.0.0.1"
TESTNET_MAGIC = bytes.fromhex("cdf2c0ef")
PROTOCOL_VERSION = 60007
PAYOUT = Decimal("1")


class RpcFailure(Exception):
    """Application-level JSON-RPC error."""


def wait_for(description, condition, seconds=90):
    deadline = time.monotonic() + seconds
    last_error = None
    while time.monotonic() < deadline:
        try:
            result = condition()
            if result:
                return result
        except (OSError, http.client.HTTPException) as error:
            last_error = error
        time.sleep(0.2)
    raise AssertionError(f"Timed out waiting for {description}: {last_error}")


def local_ports(count):
    with ExitStack() as stack:
        sockets = [stack.enter_context(closing(socket.socket())) for _ in range(count)]
        for listener in sockets:
            listener.bind((HOST, 0))
        return [listener.getsockname()[1] for listener in sockets]


class Node:
    def __init__(self, executable, directory, p2p_port, rpc_port, connect_port, options=()):
        self.executable = executable
        self.directory = directory
        self.p2p_port = p2p_port
        self.rpc_port = rpc_port
        self.authorization = "Basic " + base64.b64encode(
            f"local-test:{secrets.token_hex(24)}".encode()
        ).decode()
        self.connect_port = connect_port
        self.options = options
        self.process = None
        self.output = None

    def rpc(self, method, *params):
        with closing(http.client.HTTPConnection(HOST, self.rpc_port, timeout=3)) as connection:
            connection.request(
                "POST",
                "/",
                json.dumps({"method": method, "params": params, "id": 1}),
                {"Authorization": self.authorization, "Content-Type": "application/json"},
            )
            response = connection.getresponse()
            value = json.loads(response.read(), parse_float=Decimal)
        if value["error"]:
            raise RpcFailure(f"{method}: {value['error']}")
        return value["result"]

    def __enter__(self):
        self.directory.mkdir(exist_ok=True)
        password = base64.b64decode(self.authorization.split()[1]).decode().split(":", 1)[1]
        self.output = (self.directory / "process.log").open("ab")
        args = [
            str(self.executable),
            f"-datadir={self.directory}",
            "-testnet",
            "-server=1",
            f"-bind={HOST}:{self.p2p_port}",
            f"-port={self.p2p_port}",
            f"-connect={HOST}:{self.connect_port}",
            f"-rpcport={self.rpc_port}",
            "-rpcuser=local-test",
            f"-rpcpassword={password}",
            "-listen=1",
            "-dnsseed=0",
            "-discover=0",
            "-irc=0",
            "-upnp=0",
            "-staking=0",
            "-splash=0",
            "-min",
            *self.options,
        ]
        self.process = subprocess.Popen(args, stdout=self.output, stderr=subprocess.STDOUT)
        try:
            wait_for("RPC startup", self.ready)
        except BaseException:
            self.__exit__(None, None, None)
            raise
        return self

    def ready(self):
        if self.process.poll() is not None:
            raise AssertionError(f"Node exited during startup: {self.process.returncode}")
        return self.rpc("getinfo")

    def __exit__(self, *exc):
        if self.process is not None and self.process.poll() is None:
            try:
                self.rpc("stop")
            except (OSError, RpcFailure, http.client.HTTPException, ValueError):
                pass
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.process.terminate()
                try:
                    self.process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.process.kill()
                    self.process.wait()
        if self.output is not None:
            self.output.close()

    def restart(self):
        self.__exit__(None, None, None)
        self.__enter__()


def check_payout(executable, root, mining_timeout):
    provider_p2p, provider_rpc, requester_p2p, requester_rpc, unused = local_ports(5)
    provider_args = (
        "-faucet=1",
        f"-faucetmin={PAYOUT}",
        f"-faucetmax={PAYOUT}",
        "-faucetdaily=1.5",
    )
    with (
        Node(executable, root / "provider", provider_p2p, provider_rpc, unused, provider_args) as provider,
        Node(executable, root / "requester", requester_p2p, requester_rpc, provider_p2p) as requester,
    ):
        requester.rpc("giveme", "status")
        wait_for("provider handshake", lambda: any(peer["version"] for peer in provider.rpc("getpeerinfo")))
        wait_for("requester handshake", lambda: any(peer["version"] for peer in requester.rpc("getpeerinfo")))
        print("Mining enough local testnet blocks for a mature payout balance", flush=True)
        provider.rpc("setgenerate", True, 1)
        try:
            wait_for("mature miner balance", lambda: provider.rpc("getbalance") >= 2, seconds=mining_timeout)
        finally:
            provider.rpc("setgenerate", False)
        height = provider.rpc("getblockcount")
        wait_for("requester chain to catch up", lambda: requester.rpc("getblockcount") >= height)

        response = requester.rpc("giveme")
        assert response["status"] in ("pending", "accepted"), response
        accepted = wait_for(
            "faucet acceptance",
            lambda: accepted_request(requester.rpc("giveme", "status")),
        )
        address = accepted["address"]
        assert requester.rpc("getreceivedbyaddress", address, 0) == 0, "Payout skipped block wait"
        try:
            repeat = requester.rpc("giveme")
        except RpcFailure:
            pass
        else:
            assert repeat.get("status") != "pending", f"Cooldown accepted a new request: {repeat}"
        assert requester.rpc("giveme", "status")["address"] == address

        faucet_directory = provider.directory / "testnet2" / "faucet"
        waiting = pending_payment(faucet_directory, address)
        assert 1 <= int(waiting["due"]) - int(waiting["accepted_height"]) <= 10, waiting
        provider.restart()
        wait_for("faucet peer reconnection", lambda: any(peer["version"] for peer in provider.rpc("getpeerinfo")))
        assert pending_payment(faucet_directory, address) == waiting, "Restart changed the pending payout"
        provider.rpc("setgenerate", True, 1)
        try:
            wait_for(
                "faucet transaction confirmation",
                lambda: requester.rpc("getreceivedbyaddress", address, 1) >= PAYOUT,
                seconds=mining_timeout,
            )
            wait_for(
                "additional blocks after the maximum payout delay",
                lambda: requester.rpc("getblockcount") >= height + 12,
                seconds=mining_timeout,
            )
        finally:
            provider.rpc("setgenerate", False)
        assert requester.rpc("getreceivedbyaddress", address, 1) == PAYOUT, "Incorrect or duplicate payout"
        lines = (faucet_directory / "faucet.log").read_text(encoding="utf-8").splitlines()
        payouts = [line.split() for line in lines if address in line.split()]
        assert len(payouts) == 1 and Decimal(payouts[0][1]) == PAYOUT, payouts
        assert requester.rpc("giveme")["address"] == address, "Faucet receive address was not reused"
        print("Faucet: request accepted, retry throttled, exactly one testnet payout confirmed after provider restart")


def pending_payment(directory, address):
    state = json.loads((directory / "state.json").read_text(encoding="utf-8"))
    entries = [entry for entry in state["payments"] if entry["address"] == address]
    assert len(entries) == 1, entries
    return entries[0]


def accepted_request(response):
    if response["status"] == "failed":
        raise AssertionError(f"Faucet request failed: {response}")
    return response if response["status"] == "accepted" else None


def checksum(payload):
    return hashlib.sha256(hashlib.sha256(payload).digest()).digest()[:4]


def send_message(peer, command, payload=b""):
    peer.sendall(TESTNET_MAGIC + struct.pack("<12sI", command, len(payload)) + checksum(payload) + payload)


def read_bytes(peer, size):
    data = bytearray()
    while len(data) < size:
        packet = peer.recv(size - len(data))
        if not packet:
            raise AssertionError("Legacy peer closed the connection")
        data.extend(packet)
    return bytes(data)


def receive_command(peer, expected):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        peer.settimeout(max(0.01, deadline - time.monotonic()))
        header = read_bytes(peer, 24)
        magic, command, size, expected_hash = struct.unpack("<4s12sI4s", header)
        assert magic == TESTNET_MAGIC and size <= 1024 * 1024, "Unexpected testnet frame"
        payload = read_bytes(peer, size)
        assert checksum(payload) == expected_hash, "Unexpected checksum from legacy peer"
        if command.rstrip(b"\x00") == expected:
            return payload
    raise AssertionError(f"Legacy peer did not send {expected!r}")


def version_message(port):
    timestamp = int(time.time())
    address = (
        struct.pack("<IQ", timestamp, 1)
        + bytes.fromhex("00000000000000000000ffff7f000001")
        + struct.pack(">H", port)
    )
    subversion = b"/KumaCoin:FaucetSmoke/"
    return (
        struct.pack("<iQq", PROTOCOL_VERSION, 1, timestamp)
        + address
        + address
        + secrets.token_bytes(8)
        + bytes([len(subversion)])
        + subversion
        + struct.pack("<i", 0)
    )


def check_legacy(executable, root):
    p2p, rpc, unused = local_ports(3)
    with Node(executable, root / "legacy", p2p, rpc, unused):
        with socket.create_connection((HOST, p2p), timeout=5) as peer:
            send_message(peer, b"version", version_message(p2p))
            receive_command(peer, b"version")
            send_message(peer, b"verack")
            receive_command(peer, b"verack")
            # Valid envelope and field lengths, using only disposable test data.
            request = secrets.token_bytes(52) + struct.pack("<q", int(time.time()) + 60) + bytes(65)
            send_message(peer, b"giveme", request)
            nonce = secrets.token_bytes(8)
            send_message(peer, b"ping", nonce)
            assert receive_command(peer, b"pong") == nonce, "Legacy peer did not process the follow-up ping"
    print("Legacy: the same connection returned the ping nonce after receiving giveme")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--node", type=Path, help="faucet-enabled kumacoind")
    parser.add_argument("--legacy", type=Path, help="official KumaCoin executable")
    parser.add_argument("--mining-timeout", type=int, default=900, help="seconds allowed for each testnet mining phase")
    parser.add_argument("--test-root", type=Path, help="reuse a previous isolated smoke-test directory")
    args = parser.parse_args()
    if args.node is None and args.legacy is None:
        parser.error("specify --node, --legacy, or both")
    if args.mining_timeout <= 0:
        parser.error("--mining-timeout must be positive")
    root = args.test_root.resolve(strict=True) if args.test_root else Path(tempfile.mkdtemp(prefix="kumacoin-faucet-smoke-"))
    if not root.name.startswith("kumacoin-faucet-smoke-"):
        parser.error("--test-root must be an isolated faucet smoke-test directory")
    print(f"Isolated test data and logs: {root}", flush=True)
    if args.legacy is not None:
        check_legacy(args.legacy.resolve(strict=True), root)
    if args.node is not None:
        check_payout(args.node.resolve(strict=True), root, args.mining_timeout)


if __name__ == "__main__":
    main()
