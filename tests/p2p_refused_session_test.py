#!/usr/bin/env python3

import pathlib
import shutil
import signal
import socket
import struct
import threading

from TestHarness import Node, TestHelper, Utils

###############################################################
# p2p_refused_session_test
#
# Test sync after a refused first session, and that a client over max-clients is refused with auto bp peering
#
###############################################################

Print=Utils.Print

args=TestHelper.parse_args({"--keep-logs","-v","--leave-running","--unshared"})

Utils.Debug=args.v
testSuccessful=False

producerP2pPort=9876
goAwayMessageType=2
goAwayReasons={"duplicate": 2, "benign_other": 9}

class Relay:
    """Joins each session of one client to the producer, after a go_away in the first session when a reason is given"""
    def __init__(self, port, refuseFirstWith=None):
        self.port=port
        self.refuseFirstWith=refuseFirstWith
        self.sessions=0
        self.listener=socket.create_server(("localhost", port))
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            client, _ = self.listener.accept()
            self.sessions+=1
            refuse=self.refuseFirstWith is not None and self.sessions == 1
            threading.Thread(target=self.refuse if refuse else self.join, args=(client,), daemon=True).start()

    def refuse(self, client):
        body=struct.pack("<BI", goAwayMessageType, goAwayReasons[self.refuseFirstWith]) + bytes(32)
        with client:
            client.recv(65536)
            client.sendall(struct.pack("<I", len(body)) + body)
            try:
                while client.recv(65536):
                    pass
            except OSError:
                pass

    def join(self, client):
        producer=socket.create_connection(("localhost", producerP2pPort))
        threading.Thread(target=self.forward, args=(client, producer), daemon=True).start()
        self.forward(producer, client)

    @staticmethod
    def forward(source, target):
        try:
            while data := source.recv(65536):
                target.sendall(data)
        except OSError:
            pass
        for s in (source, target):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

nodes=[]

def launchNode(extraArgs):
    nodeId=len(nodes)
    dataDir=Utils.getNodeDataDir(nodeId)
    cmd=[
        Utils.EosServerPath,
        '--plugin', 'eosio::chain_api_plugin',
        '--plugin', 'eosio::net_api_plugin',
        '--config-dir', dataDir,
        '--data-dir', dataDir,
        '--chain-state-db-size-mb', '256',
        '--http-server-address', f'localhost:{8888 + nodeId}',
        '--p2p-listen-endpoint', f'localhost:{producerP2pPort + nodeId}',
        '--connection-cleanup-period', '2'
    ] + extraArgs
    nodes.append(Node('localhost', 8888 + nodeId, nodeId, data_dir=pathlib.Path(dataDir), config_dir=pathlib.Path(dataDir), cmd=cmd))
    assert Utils.waitForBool(lambda: nodes[nodeId].checkPulse(), timeout=60)
    return nodes[-1]

def launchClient(relay):
    return launchNode(['--p2p-peer-address', f'localhost:{relay.port}', '--sync-fetch-span', '1'])

def openClientPorts(node):
    connections=node.processUrllibRequest('net', 'connections')['payload']
    return {c['remote_port'] for c in connections if c['is_socket_open'] and c['last_handshake']['generation'] > 0}

try:
    TestHelper.printSystemInfo("BEGIN")

    Print("Launch a producer with auto bp peering and room for two clients")
    producer=launchNode(['-e', '-p', 'eosio', '--max-clients', '2', '--p2p-max-nodes-per-host', '10',
                         '--p2p-auto-bp-peer', 'defproducera,localhost:9999'])
    assert producer.waitForBlock(20, timeout=60)

    Print("Sync two clients whose first session is refused")
    relays=[Relay(9901, "benign_other"), Relay(9902, "duplicate")]
    clients=[launchClient(relay) for relay in relays]
    for relay, client in zip(relays, clients):
        Print(f"Wait for the client whose first session is refused with {relay.refuseFirstWith}")
        assert client.waitForBlock(20, timeout=60)
        assert relay.sessions == 2, f"expected one refused session and one sync session, got {relay.sessions}"

    Print("Connect a third client")
    connectedPorts=openClientPorts(producer)
    assert len(connectedPorts) == 2, f"expected two connected clients, got {connectedPorts}"
    extraRelay=Relay(9903)
    launchClient(extraRelay)
    Print("Wait for the producer to refuse the third client twice")
    assert Utils.waitForBool(lambda: extraRelay.sessions >= 3, timeout=60)

    assert connectedPorts <= openClientPorts(producer), "a connected client was closed for the client over max-clients"
    assert [relay.sessions for relay in relays] == [2, 2], "a connected client had to connect again"
    Print("Wait for the connected clients to receive another block")
    headBlockNum=producer.getHeadBlockNum()
    for client in clients:
        assert client.waitForBlock(headBlockNum + 1, timeout=60)

    testSuccessful=True
finally:
    Utils.ShuttingDown=True

    if not args.leave_running:
        for node in nodes:
            node.kill(signal.SIGTERM)

    if not (args.leave_running or args.keep_logs or not testSuccessful):
        shutil.rmtree(Utils.DataPath, ignore_errors=True)

    if testSuccessful:
        Print("Test succeeded.")
    else:
        Print("Test failed.")

exitCode = 0 if testSuccessful else 1
exit(exitCode)
