#!/usr/bin/env python3

# This script tests that the compiled binaries produce expected output in
# response to the `--help` option. It also contains a couple of additional
# CLI-related checks as well as test cases for CLI bugfixes.

import base64
import datetime
import hashlib
import http.server
import json
import subprocess
import tempfile
import threading
import re
import os
import pty
import time
import tty
import shlex
import shutil
import signal
import zlib
from pathlib import Path

from TestHarness import Account, Node, ReturnType, TestHelper, Utils, WalletMgr

testSuccessful=False

# A leased port nothing listens on: clio commands that must not reach any nodeop point here.
unboundNodeopUrl = f'http://127.0.0.1:{Utils.getPort(Utils.PortAlternateService)}'

def nodeop_help_test():
    """Test that nodeop help contains option descriptions"""
    help_text = subprocess.check_output(["./programs/nodeop/nodeop", "--help"])

    assert(re.search(b'Application.*Options', help_text))
    assert(re.search(b'Options for .*_plugin', help_text))


def clio_help_test(args):
    """Test that clio help contains option and subcommand descriptions"""
    help_text = subprocess.check_output(["./programs/clio/clio"] + args)

    assert(b'Options:' in help_text)
    assert(b'Subcommands:' in help_text)


def clio_zsh_completion_test():
    """The generated zsh completion script parses; descriptions such as "Don't" carry quotes."""
    script = subprocess.check_output(['./programs/clio/clio', '--no-auto-kiod', 'generate-completion', 'zsh'])
    # A POSIX shell lexer rejects the same unbalanced single quotes zsh does; it runs where zsh is not installed.
    shlex.split(script.decode(), comments=True)
    zsh = shutil.which('zsh')
    if zsh:
        result = subprocess.run([zsh, '-fn'], input=script, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert result.returncode == 0, result.stderr.decode()

def cli11_bugfix_test():
    """Test that subcommand names can be used as option arguments"""
    completed_process = subprocess.run(
        ['./programs/clio/clio', '--no-auto-kiod', '-u', unboundNodeopUrl + '/',
         'push', 'action', 'accout', 'action', '["data"]', '-p', 'wallet'],
        check=False,
        stderr=subprocess.PIPE)

    # The above command must fail because there is no server running
    # at unboundNodeopUrl.
    assert(completed_process.returncode != 0)

    # Make sure that the command failed because of the connection error,
    # not the command line parsing error.
    assert(b'Failed http request to nodeop' in completed_process.stderr), completed_process.stderr.decode()


def cli11_optional_option_arg_test():
    """Test that options like --password can be specified without a value"""
    chain = 'cf057bbfb72640471fd910bcb67639c22df9f92470936cddc1ade0e2f2e7dc4f'
    key = '5Jgfqh3svgBZvCAQkcnUX8sKmVUkaUekYDGqFakm52Ttkc5MBA4'

    output = subprocess.check_output(['./programs/clio/clio', '--no-auto-kiod', 'sign',
                                      '-c', chain, '-k', '{}'],
                                     input=key.encode(),
                                     stderr=subprocess.DEVNULL)
    assert(b'signatures' in output)

    output = subprocess.check_output(['./programs/clio/clio', '--no-auto-kiod', 'sign',
                                      '-c', chain, '-k', key, '{}'])
    assert(b'signatures' in output)

def clio_sign_test():
    """Test that sign can on both regular and packed transactions"""
    chain = 'cf057bbfb72640471fd910bcb67639c22df9f92470936cddc1ade0e2f2e7dc4f'
    key = '5Jgfqh3svgBZvCAQkcnUX8sKmVUkaUekYDGqFakm52Ttkc5MBA4'

    # regular trasaction
    trx = (
        '{'
        '"expiration": "2019-08-01T07:15:49",'
        '"ref_block_num": 34881,'
        '"ref_block_prefix": 2972818865,'
        '"max_net_usage_words": 0,'
        '"max_cpu_usage_ms": 0,'
        '"delay_sec": 0,'
        '"context_free_actions": [],'
        '"actions": [{'
            '"account": "sysio.token",'
            '"name": "transfer",'
            '"authorization": [{'
            '"actor": "sysio",'
            '"permission": "active"'
        '}'
        '],'
        '"data": "000000000000a6690000000000ea305501000000000000000453595300000000016d"'
       '}'
       '],'
        '"transaction_extensions": [],'
        '"context_free_data": []'
    '}')

    output = subprocess.check_output(['./programs/clio/clio', '--no-auto-kiod', 'sign',
                                      '-c', chain, '-k', key, trx])
    # make sure it is signed
    assert(b'signatures' in output)
    # make sure fields are kept
    assert(b'"expiration": "2019-08-01T07:15:49"' in output)
    assert(b'"ref_block_num": 34881' in output)
    assert(b'"ref_block_prefix": 2972818865' in output)
    assert(b'"account": "sysio.token"' in output)
    assert(b'"name": "transfer"' in output)
    assert(b'"actor": "sysio"' in output)
    assert(b'"permission": "active"' in output)
    assert(b'"data": "000000000000a6690000000000ea305501000000000000000453595300000000016d"' in output)

    packed_trx = ' { "signatures": [], "compression": "none", "packed_context_free_data": "", "packed_trx": "a591425d4188b19d31b1000000000100a6823403eab0c7000000572d3ccdcd010000000000eab0c700000000a8ed323222000000000000a6690000000000ea305501000000000000000453595300000000016d00" } '

    # Test packed transaction is unpacked. Only with options --print-request and --public-key
    # the sign request is dumped to stderr.
    cmd = ['./programs/clio/clio', '--print-request', '--no-auto-kiod', 'sign', '-c', chain, '--public-key', 'SYS8Dq1KosJ9PMn1vKQK3TbiihgfUiDBUsz471xaCE6eYUssPB1KY', packed_trx]
    outs=None
    errs=None
    try:
        popen=subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        outs,errs=popen.communicate()
        popen.wait()
    except subprocess.CalledProcessError as ex:
        print(f"STDOUT: {ex.output}")
        print(f"STDERR: {ex.stderr}")
    # make sure fields are unpacked
    assert(b'"expiration": "2019-08-01T07:15:49"' in errs)
    assert(b'"ref_block_num": 34881' in errs)
    assert(b'"ref_block_prefix": 2972818865' in errs)
    assert(b'"account": "sysio.token"' in errs)
    assert(b'"name": "transfer"' in errs)
    assert(b'"actor": "sysio"' in errs)
    assert(b'"permission": "active"' in errs)
    assert(b'"data": "000000000000a6690000000000ea305501000000000000000453595300000000016d"' in errs)

    # Test packed transaction is signed.
    output = subprocess.check_output(['./programs/clio/clio', '--no-auto-kiod', 'sign',
                                      '-c', chain, '-k', key, packed_trx])
    # Make sure signatures not empty
    assert(b'signatures' in output)
    assert(b'"signatures": []' not in output)

def clio_zlib_packed_trx_test():
    """Test that convert unpack_transaction and sign accept a zlib-compressed packed transaction"""
    chain = 'cf057bbfb72640471fd910bcb67639c22df9f92470936cddc1ade0e2f2e7dc4f'
    key = '5Jgfqh3svgBZvCAQkcnUX8sKmVUkaUekYDGqFakm52Ttkc5MBA4'
    packed_trx_hex = 'a591425d4188b19d31b1000000000100a6823403eab0c7000000572d3ccdcd010000000000eab0c700000000a8ed323222000000000000a6690000000000ea305501000000000000000453595300000000016d00'
    # The transaction and the packed empty context-free data list, each zlib-compressed.
    packed_trx = json.dumps({
        'signatures': [],
        'compression': 'zlib',
        'packed_context_free_data': zlib.compress(bytes.fromhex('00')).hex(),
        'packed_trx': zlib.compress(bytes.fromhex(packed_trx_hex)).hex(),
    })

    outs, errs = processClioCommand(['./programs/clio/clio', '--no-auto-kiod', 'convert', 'unpack_transaction', packed_trx])
    assert b'"ref_block_num": 34881' in outs, errs
    assert b'"name": "transfer"' in outs, errs

    output = subprocess.check_output(['./programs/clio/clio', '--no-auto-kiod', 'sign',
                                      '-c', chain, '-k', key, packed_trx])
    assert b'"compression": "none"' in output
    assert b'"signatures": []' not in output

def clio_get_block_info_range_test():
    """Test that get block --info takes only a block number that fits uint32_t"""
    def get_block_info(block_num):
        return subprocess.run(['./programs/clio/clio', '--no-auto-kiod', '-u', unboundNodeopUrl + '/',
                               'get', 'block', '--info', block_num],
                              check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    # The largest block number is accepted: the command gets as far as the request to nodeop.
    completed = get_block_info('4294967295')
    assert completed.returncode != 0
    assert b'Failed http request to nodeop' in completed.stderr, completed.stderr.decode()

    # One past it, and 2^32 + 1 whose low 32 bits are block 1, are refused before any request.
    for block_num in ['4294967296', '4294967297']:
        completed = get_block_info(block_num)
        assert completed.returncode != 0
        assert b'Invalid block num: ' + block_num.encode() in completed.stderr, completed.stderr.decode()
        assert b'Failed http request to nodeop' not in completed.stderr, completed.stderr.decode()

def runClio(args):
    """Run clio with `args` and return the completed process, stdout and stderr captured"""
    return subprocess.run(['./programs/clio/clio', '--no-auto-kiod', *args],
                          check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

def processClioCommand(cmd):
    outs = None
    errs = None
    try:
        popen=subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        outs, errs = popen.communicate()
        popen.wait()
    except subprocess.CalledProcessError as ex:
        print(f"STDOUT: {ex.output}")
        print(f"STDERR: {ex.stderr}")
    return outs, errs

def clio_abi_file_test():
    """Test option --abi-file """
    token_abi_path = os.path.abspath(os.getcwd() + '/contracts/sysio.token/sysio.token.abi')
    system_abi_path = os.path.abspath(os.getcwd() + '/contracts/sysio.system/sysio.system.abi')
    token_abi_file_arg = 'sysio.token' + ':' + token_abi_path
    system_abi_file_arg = 'sysio' + ':' + system_abi_path

    # no option --abi-file
    account = 'sysio.token'
    action = 'transfer'
    unpacked_action_data = '{"from":"aaa","to":"bbb","quantity":"10.0000 SYS","memo":"hello"}'
    # unboundNodeopUrl keeps clio from reaching any running nodeop.
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, 'convert', 'pack_action_data', account, action, unpacked_action_data]
    outs, errs = processClioCommand(cmd)
    assert(b'Failed http request to nodeop' in errs)

    # invalid option --abi-file
    invalid_abi_arg = 'sysio.token' + ' ' + token_abi_path
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', invalid_abi_arg, 'convert', 'pack_action_data', account, action, unpacked_action_data]
    outs, errs = processClioCommand(cmd)
    assert(b'please specify --abi-file in form of <contract name>:<abi file path>.' in errs)

    # pack token transfer data
    account = 'sysio.token'
    action = 'transfer'
    unpacked_action_data = '{"from":"aaa","to":"bbb","quantity":"10.0000 SYS","memo":"hello"}'
    packed_action_data = '0000000000008c31000000000000ce39a08601000000000004535953000000000568656c6c6f'
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', token_abi_file_arg, 'convert', 'pack_action_data', account, action, unpacked_action_data]
    outs, errs = processClioCommand(cmd)
    actual = outs.strip()
    assert(actual.decode('utf-8') == packed_action_data)

    # unpack token transfer data
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', token_abi_file_arg, 'convert', 'unpack_action_data', account, action, packed_action_data]
    outs, errs = processClioCommand(cmd)
    assert(b'"from": "aaa"' in outs)
    assert(b'"to": "bbb"' in outs)
    assert(b'"quantity": "10.0000 SYS"' in outs)
    assert(b'"memo": "hello"' in outs)

    # pack account create data
    account = 'sysio'
    action = 'newaccount'

    unpacked_action_data = """{
        "creator": "sysio",
        "name": "bob",
        "owner": {
          "threshold": 1,
          "keys": [{
              "key": "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV",
              "weight": 1
            }
          ],
          "accounts": []
        },
        "active": {
          "threshold": 1,
          "keys": [{
              "key": "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV",
              "weight": 1
            }
          ],
          "accounts": []
        }
    }"""

    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', system_abi_file_arg, 'convert', 'pack_action_data', account, action, unpacked_action_data]
    # the packed data hex changed because of the change to sysio in unpacked_action_data above
    packed_action_data = '0000000000eab0c70000000000000e3d01000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf01000001000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf010000'
    outs, errs = processClioCommand(cmd)
    actual = outs.strip()
    assert(actual.decode('utf-8') == packed_action_data)

    # unpack account create data
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', system_abi_file_arg, 'convert', 'unpack_action_data', account, action, packed_action_data]
    outs, errs = processClioCommand(cmd)
    assert(b'"creator": "sysio"' in outs)
    assert(b'"name": "bob"' in outs)

    # pack transaction
    unpacked_trx = """{
        "expiration": "2021-07-18T04:21:14",
        "ref_block_num": 494,
        "ref_block_prefix": 2118878731,
        "max_net_usage_words": 0,
        "max_cpu_usage_ms": 0,
        "delay_sec": 0,
        "context_free_actions": [],
        "actions": [{
            "account": "sysio",
            "name": "newaccount",
            "authorization": [{
                "actor": "sysio",
                "permission": "active"
                }
            ],
            "data": {
                "creator": "sysio",
                "name": "bob",
                "owner": {
                "threshold": 1,
                "keys": [{
                    "key": "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV",
                    "weight": 1
                    }
                ],
                "accounts": []
                },
                "active": {
                "threshold": 1,
                "keys": [{
                    "key": "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV",
                    "weight": 1
                    }
                ],
                "accounts": []
                }
            },
            "hex_data": "0000000000ea30550000000000000e3d01000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf01000001000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf010000"
            },
            {
            "account": "sysio.token",
            "name": "transfer",
            "authorization": [{
                "actor": "aaa",
                "permission": "active"
                }
            ],
            "data": {
                "from": "aaa",
                "to": "bbb",
                "quantity": "10.0000 SYS",
                "memo": "hello"
            },
            "hex_data": "0000000000008c31000000000000ce39a08601000000000004535953000000000568656c6c6f"
            }
        ],
        "signatures": [
            "SIG_K1_K3LfbB7ZV2DNBu67iSn3yUMseTdiwoT49gAcwSZVT1QTvGXVHjkcvKqhentCW4FJngZJ1H9gBRSWgo9UPiWEXWHyKpXNCZ"
        ],
        "context_free_data": []
    }"""

    expected_output = b'3aacf360ee010b864b7e00000000020000000000eab0c700409e9a2264b89a010000000000eab0c700000000a8ed3232640000000000eab0c70000000000000e3d01000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf01000001000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf01000000a6823403eab0c7000000572d3ccdcd010000000000008c3100000000a8ed3232260000000000008c31000000000000ce39a08601000000000004535953000000000568656c6c6f00'
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', system_abi_file_arg, token_abi_file_arg, 'convert', 'pack_transaction', '--pack-action-data', unpacked_trx]
    outs, errs = processClioCommand(cmd)
    assert(expected_output in outs)

    # unpack transaction
    packed_trx = """{
        "signatures": [
            "SIG_K1_K3LfbB7ZV2DNBu67iSn3yUMseTdiwoT49gAcwSZVT1QTvGXVHjkcvKqhentCW4FJngZJ1H9gBRSWgo9UPiWEXWHyKpXNCZ"
        ],
        "compression": "none",
        "packed_context_free_data": "",
        "packed_trx": "3aacf360ee010b864b7e00000000020000000000eab0c700409e9a2264b89a010000000000eab0c700000000a8ed3232640000000000eab0c70000000000000e3d01000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf01000001000000010002c0ded2bc1f1305fb0faac5e6c03ee3a1924234985427b6167ca569d13df435cf01000000a6823403eab0c7000000572d3ccdcd010000000000008c3100000000a8ed3232260000000000008c31000000000000ce39a08601000000000004535953000000000568656c6c6f00"
    }"""
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', system_abi_file_arg, token_abi_file_arg, 'convert', 'unpack_transaction', '--unpack-action-data', packed_trx]
    outs, errs = processClioCommand(cmd)
    assert(b'"creator": "sysio"' in outs)
    assert(b'"name": "bob"' in outs)

    assert(b'"from": "aaa"' in outs)
    assert(b'"to": "bbb"' in outs)
    assert(b'"quantity": "10.0000 SYS"' in outs)
    assert(b'"memo": "hello"' in outs)

def abi_file_with_nodeop_test():
    """Verify --abi-file is honored when clio submits actions through nodeop."""
    # push action token transfer with option `--abi-file`
    global testSuccessful
    malicious_token_abi_path = None
    node = None
    walletMgr = None
    try:
        biosDir = os.path.abspath(os.getcwd() + "/libraries/testing/contracts/sysio.bios")
        contractDir = os.path.abspath(os.getcwd() + "/contracts/sysio.token")
        # make a malicious abi file by switching 'from' and 'to' in sysio.token.abi
        token_abi_path = os.path.abspath(os.getcwd() + '/contracts/sysio.token/sysio.token.abi')
        token_abi_file_arg = 'sysio.token' + ':' + token_abi_path
        malicious_token_abi_path = os.path.abspath(os.getcwd() + '/contracts/sysio.token/malicious.sysio.token.abi')
        shutil.copyfile(token_abi_path, malicious_token_abi_path)
        replaces = [["from", "malicious"], ["to", "from"], ["malicious", "to"]]
        for replace in replaces:
            with open(malicious_token_abi_path, 'r+') as f:
                abi = f.read()
                abi = re.sub(replace[0], replace[1], abi)
                f.seek(0)
                f.write(abi)
                f.truncate()

        tries = 30
        nodeopPort = TestHelper.DEFAULT_PORT
        p2pPort = Utils.getPort(Utils.PortBiosP2P)
        while not Utils.arePortsAvailable({nodeopPort, p2pPort}):
            Utils.Print(f"ERROR: Another process is listening on nodeop test port {nodeopPort}. wait...")
            if tries == 0:
                assert False
            tries -= 1
            time.sleep(2)
        nodeId = 'bios'
        data_dir = Utils.getNodeDataDir(nodeId)
        os.makedirs(data_dir, exist_ok=True)
        walletMgr = WalletMgr(True)
        walletMgr.launch()
        cmd = f"./programs/nodeop/nodeop -e -p sysio --signature-provider wire-1,wire,wire,SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV,KEY:5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3 --plugin sysio::trace_api_plugin --plugin sysio::producer_plugin --plugin sysio::producer_api_plugin --plugin sysio::chain_api_plugin --plugin sysio::chain_plugin --plugin sysio::http_plugin --access-control-allow-origin=* --http-validate-host=false --p2p-listen-endpoint=0.0.0.0:{p2pPort} --http-server-address=localhost:{nodeopPort} --http-max-response-time-ms 990000 --max-transaction-time=-1 --resource-monitor-not-shutdown-on-threshold-exceeded " + "--data-dir " + data_dir + " --config-dir " + data_dir
        node = Node('localhost', nodeopPort, nodeId, data_dir=Path(data_dir), config_dir=Path(data_dir), cmd=shlex.split(cmd), launch_time=datetime.datetime.now().strftime('%Y_%m_%d_%H_%M_%S'), walletMgr=walletMgr)
        if not node or not Utils.waitForBool(node.checkPulse, timeout=15):
            Utils.Print("ERROR: node doesn't appear to be running...")
            assert False, "node doesn't appear to be running"
        node.waitForBlock(2)
        accountNames = ["sysio", "sysio.token", "alice", "bob"]
        accounts = []
        for name in accountNames:
            account = Account(name)
            account.ownerPrivateKey = account.activePrivateKey = "5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3"
            account.ownerPublicKey = account.activePublicKey = "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV"
            accounts.append(account)
        walletMgr.create('sysio', [accounts[0]])
        node.createAccount(accounts[1], accounts[0], stakedDeposit=0)
        node.publishContract(accounts[0], biosDir, 'sysio.bios.wasm', 'sysio.bios.abi')
        node.publishContract(accounts[1], contractDir, 'sysio.token.wasm', 'sysio.token.abi')
        node.setPriv(accounts[1], accounts[0], waitForTransBlock=True)
        raw_abi_result = node.processUrllibRequest("chain", "get_raw_abi", payload = {"account_name":"sysio.token"})
        Utils.Print("raw abi result: %s" % raw_abi_result)
        raw_abi_hash = raw_abi_result['payload']['abi_hash']
        raw_code_hash = raw_abi_result['payload']['code_hash']
        Utils.Print("raw abi hash: %s" % raw_abi_hash)
        clio_abi_hash = node.processClioCmd('convert abi_to_hash ' + contractDir + '/sysio.token.abi', 'convert abi to hash', silentErrors=False, exitOnError=True, returnType=ReturnType.raw)
        Utils.Print("clio abi hash: %s" % clio_abi_hash)
        assert(raw_abi_hash in clio_abi_hash);
        clio_wasm_hash = node.processClioCmd('convert wasm_to_hash ' + contractDir + '/sysio.token.wasm', 'convert wasm to hash', silentErrors=False, exitOnError=True, returnType=ReturnType.raw)
        Utils.Print("clio wasm hash: %s" % clio_wasm_hash)
        assert(raw_code_hash in clio_wasm_hash);
        account = 'sysio.token'
        action = 'create'
        data = '{"issuer":"sysio.token","maximum_supply":"100000.0000 SYS","can_freeze":"0","can_recall":"0","can_whitelist":"0"}'
        permission = '--permission sysio.token@active'
        node.pushMessage(account, action, data, permission)
        action = 'issue'
        data = '{"from":"sysio.token","to":"sysio.token","quantity":"100000.0000 SYS","memo":"issue"}'
        node.pushMessage(account, action, data, permission)
        node.createAccount(accounts[2], accounts[0], stakedDeposit=0)
        node.createAccount(accounts[3], accounts[0], stakedDeposit=0)

        node.transferFunds(accounts[1], accounts[2], '100.0000 SYS')

        node.processClioCmd('set abi sysio.token ' + malicious_token_abi_path, 'set malicious sysio.token abi', returnType=ReturnType.raw)

        cmdArr = node.transferFundsCmdArr(accounts[2], accounts[3], '25.0000 SYS', 'm', None, False, False, 90, False)
        cmdArr.insert(6, '--print-request')
        cmdArr.insert(7, '--abi-file')
        cmdArr.insert(8, token_abi_file_arg)
        Utils.runCmdArrReturnStr(cmdArr)
        balance = node.getCurrencyBalance('sysio.token', 'alice')
        assert balance == '75.0000 SYS\n'
        testSuccessful=True
    except Exception as e:
        testSuccessful=False
        Utils.Print(e.args)
    finally:
        if testSuccessful:
            Utils.Print("Test succeeded.")
        else:
            Utils.Print("Test failed.")
        if node:
            if not node.killed:
                node.kill(signal.SIGKILL)
        if testSuccessful:
            Utils.Print("Cleanup nodeop data.")
            shutil.rmtree(Utils.DataPath)

        if malicious_token_abi_path:
            if os.path.exists(malicious_token_abi_path):
                os.remove(malicious_token_abi_path)

        if walletMgr:
            walletMgr.testFailed = not testSuccessful

def clio_protobuf_abi_test():
    """Test that clio can pack/unpack protobuf action data using --abi-file"""
    proto_abi_path = os.path.abspath(os.getcwd() + '/unittests/test-contracts/proto_abi_test/proto_abi_test.abi')
    if not os.path.exists(proto_abi_path):
        Utils.Print("SKIP: proto_abi_test.abi not found at %s" % proto_abi_path)
        return
    proto_abi_file_arg = 'prototest' + ':' + proto_abi_path

    # pack hiproto action data (flattened protobuf type)
    account = 'prototest'
    action = 'hiproto'
    unpacked_action_data = '{"id":1,"type":2,"note":"hello"}'
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', proto_abi_file_arg,
           'convert', 'pack_action_data', account, action, unpacked_action_data]
    outs, errs = processClioCommand(cmd)
    packed_data = outs.strip().decode('utf-8')
    assert len(packed_data) > 0, "pack_action_data returned empty result for protobuf action"
    Utils.Print("protobuf pack_action_data: %s -> %s" % (unpacked_action_data, packed_data))

    # unpack the packed data and verify round-trip
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', proto_abi_file_arg,
           'convert', 'unpack_action_data', account, action, packed_data]
    outs, errs = processClioCommand(cmd)
    assert b'"id": 1' in outs, "unpack missing id field"
    assert b'"type": 2' in outs, "unpack missing type field"
    assert b'"note": "hello"' in outs, "unpack missing note field"
    Utils.Print("protobuf unpack_action_data round-trip OK")

    # pack pbaction (different action, same protobuf type)
    action = 'pbaction'
    unpacked_action_data = '{"id":99,"type":0,"note":"test"}'
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', proto_abi_file_arg,
           'convert', 'pack_action_data', account, action, unpacked_action_data]
    outs, errs = processClioCommand(cmd)
    packed_data2 = outs.strip().decode('utf-8')
    assert len(packed_data2) > 0, "pack_action_data returned empty result for pbaction"

    # unpack and verify
    cmd = ['./programs/clio/clio', '-u', unboundNodeopUrl, '--abi-file', proto_abi_file_arg,
           'convert', 'unpack_action_data', account, action, packed_data2]
    outs, errs = processClioCommand(cmd)
    assert b'"id": 99' in outs, "unpack missing id=99"
    assert b'"note": "test"' in outs, "unpack missing note=test"
    Utils.Print("protobuf pbaction round-trip OK")

def clio_convert_name_test():
    """Test 'clio convert name' prints both interpretations and exits non-zero on bad input"""
    # Valid sysio::name only ("sysio" contains letters, so stoull throws std::invalid_argument)
    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', 'convert', 'name', 'sysio'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode == 0, f"stderr={completed.stderr!r}"
    assert b'As sysio::name : "sysio" -> uint64_t: 14389258095169634304' in completed.stdout
    assert b'As uint64_t' not in completed.stdout

    # Valid uint64_t only (20 digits, exceeds sysio::name's 13-char limit)
    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', 'convert', 'name', '14389258095169634304'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode == 0, f"stderr={completed.stderr!r}"
    assert b'As uint64_t    : 14389258095169634304 -> sysio::name: "sysio"' in completed.stdout
    assert b'As sysio::name' not in completed.stdout

    # Valid under both interpretations: "12345" is a valid sysio::name and a valid uint64_t
    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', 'convert', 'name', '12345'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode == 0, f"stderr={completed.stderr!r}"
    assert b'As sysio::name : "12345" -> uint64_t: 614251516705898496' in completed.stdout
    assert b'As uint64_t    : 12345 -> sysio::name: "..........s3d"' in completed.stdout

    # 0x-prefixed hex parses as uint64_t; not a valid name
    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', 'convert', 'name', '0xdeadbeef'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode == 0, f"stderr={completed.stderr!r}"
    assert b'As uint64_t    : 3735928559 -> sysio::name: "......aypqzij"' in completed.stdout
    assert b'As sysio::name' not in completed.stdout

    # Neither interpretation valid: uppercase letters are not legal in names, and not a number
    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', 'convert', 'name', 'INVALID'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode != 0, "expected non-zero exit for invalid input"
    assert b'ERROR: Input is neither a valid sysio::name nor a uint64_t' in completed.stderr

    # Digits are decimal whatever the leading zeros; only a 0x prefix selects hexadecimal. None of these is a name.
    for number, value, as_name in (('010', 10, '............e'),
                                   ('08', 8, '............c'),
                                   ('00', 0, ''),
                                   ('18446744073709551615', 18446744073709551615, 'zzzzzzzzzzzzj'),
                                   ('0xffffffffffffffff', 18446744073709551615, 'zzzzzzzzzzzzj'),
                                   ('0x0000000000000000a', 10, '............e'),
                                   ('0XA', 10, '............e')):
        completed = runClio(['convert', 'name', number])
        assert completed.returncode == 0, (number, completed.stderr)
        assert completed.stdout == f'As uint64_t    : {value} -> sysio::name: "{as_name}"\n'.encode(), \
            (number, completed.stdout)

    # Both a name and a decimal number.
    completed = runClio(['convert', 'name', '11'])
    assert completed.returncode == 0, completed.stderr
    assert completed.stdout == (b'As sysio::name : "11" -> uint64_t: 594475150812905472\n'
                                b'As uint64_t    : 11 -> sysio::name: "............f"\n'), completed.stdout

    # Signs, whitespace, values past uint64_t and a bare or misplaced prefix are neither a name nor a number.
    for bad in ('-1', '+1', ' 1', '1 ', '-0', '18446744073709551616', '0x10000000000000000', '0x', '0x-1', '00x1'):
        completed = runClio(['convert', 'name', bad])
        assert completed.returncode != 0, (bad, completed.stdout)
        assert completed.stdout == b'', (bad, completed.stdout)
        assert b'ERROR: Input is neither a valid sysio::name nor a uint64_t' in completed.stderr, \
            (bad, completed.stderr)

def clio_convert_wasm_to_hash_test():
    """Test that `convert wasm_to_hash` prints the digest of a binary WASM file and fails on anything else"""
    with tempfile.TemporaryDirectory() as tmp:
        wasm = b'\x00asm\x01\x00\x00\x00'
        wasm_path = os.path.join(tmp, 'empty.wasm')
        Path(wasm_path).write_bytes(wasm)
        completed = runClio(['convert', 'wasm_to_hash', wasm_path])
        assert completed.returncode == 0, completed.stderr
        assert completed.stdout == f'WASM hash: {hashlib.sha256(wasm).hexdigest()}\n'.encode(), completed.stdout

        wast_path = os.path.join(tmp, 'module.wast')
        Path(wast_path).write_bytes(b'(module)')
        completed = runClio(['convert', 'wasm_to_hash', wast_path])
        assert completed.returncode != 0, completed.stdout
        assert completed.stdout == b'', completed.stdout
        assert f"ERROR: {wast_path} doesn't look like a binary WASM file".encode() in completed.stderr, completed.stderr

def clio_convert_hex_test():
    """Test that `convert pack_hex` and `convert unpack_hex` round-trip ABI and built-in types, and that a failed
    conversion exits non-zero with nothing on stdout"""
    def pack(type_name, value, *args):
        completed = runClio(['convert', 'pack_hex', '--type', type_name, *args, json.dumps(value)])
        assert completed.returncode == 0, (type_name, completed.stderr)
        return json.loads(completed.stdout)

    def unpack(packed, *args):
        completed = runClio(['convert', 'unpack_hex', *args, packed])
        assert completed.returncode == 0, (args, completed.stderr)
        return json.loads(completed.stdout)

    def assert_fails(command, *args):
        completed = runClio(['convert', command, *args])
        assert completed.returncode != 0, (command, args, completed.stdout)
        assert completed.stdout == b'', (command, args, completed.stdout)
        assert b'ERROR: Unable to convert' in completed.stderr, (command, args, completed.stderr)

    # A type the ABI serializer knows without an ABI.
    assert pack('uint16', 258) == '0201'
    assert unpack('0201', '--type', 'uint16') == 258

    # Built-in types the ABI serializer does not know.
    action = {'account': 'sysio.token', 'name': 'transfer', 'authorization': [], 'data': 'abcd'}
    action_hex = '00a6823403eab0c7000000572d3ccdcd0002abcd'
    assert pack('action', action) == action_hex
    assert unpack(action_hex, '--type', 'action') == action
    trx = {'expiration': '2019-08-01T07:15:49', 'ref_block_num': 34881, 'ref_block_prefix': 2972818865,
           'max_net_usage_words': 0, 'max_cpu_usage_ms': 0, 'delay_sec': 0, 'context_free_actions': [],
           'actions': [dict(action, authorization=[{'actor': 'alice', 'permission': 'active'}])],
           'transaction_extensions': []}
    trx_hex = pack('transaction', trx)
    assert unpack(trx_hex, '--type', 'transaction') == trx

    # Without --type the first built-in type that unpacks is printed.
    assert unpack(trx_hex) == trx

    # A type an ABI file defines is used instead of the built-in type of the same name, even when only the built-in
    # type can read the data.
    with tempfile.TemporaryDirectory() as tmp:
        abi_path = os.path.join(tmp, 'test.abi')
        Path(abi_path).write_text(json.dumps({
            'version': 'sysio::abi/1.2',
            'structs': [{'name': 'action', 'base': '', 'fields': [{'name': 'who', 'type': 'name'},
                                                                  {'name': 'what', 'type': 'name'},
                                                                  {'name': 'extra', 'type': 'uint16'}]}]}))
        # These bytes are also a built-in action with no authorization and no data.
        abi_action = {'who': 'sysio.token', 'what': 'transfer', 'extra': 0}
        abi_action_hex = '00a6823403eab0c7000000572d3ccdcd0000'
        assert unpack(abi_action_hex, '--type', 'action') == dict(action, data='')
        assert pack('action', abi_action, '--abi-file', abi_path) == abi_action_hex
        assert unpack(abi_action_hex, '--type', 'action', '--abi-file', abi_path) == abi_action
        assert_fails('unpack_hex', '--type', 'action', '--abi-file', abi_path, action_hex)

        long_abi_path = os.path.join(tmp, 'long.abi')
        Path(long_abi_path).write_text(json.dumps({
            'version': 'sysio::abi/1.2',
            'structs': [{'name': 'action', 'base': '',
                         'fields': [{'name': 'who', 'type': 'name'}, {'name': 'hash', 'type': 'checksum256'}]}]}))
        assert_fails('pack_hex', '--type', 'action', '--abi-file', long_abi_path, json.dumps(action))
        assert_fails('unpack_hex', '--type', 'action', '--abi-file', long_abi_path, action_hex)

        # An ABI file the serializer rejects is an error, not a reason to use the built-in type.
        bad_abi_path = os.path.join(tmp, 'bad.abi')
        Path(bad_abi_path).write_text(json.dumps({
            'version': 'sysio::abi/1.2',
            'structs': [{'name': 'action', 'base': '', 'fields': [{'name': 'who', 'type': 'nosuchtype'}]}]}))
        for command, data in (('pack_hex', json.dumps(action)), ('unpack_hex', action_hex)):
            completed = runClio(['convert', command, '--type', 'action', '--abi-file', bad_abi_path, data])
            assert completed.returncode != 0, (command, completed.stdout)
            assert completed.stdout == b'', (command, completed.stdout)

    # Unknown types and payloads the type cannot read fail.
    assert_fails('pack_hex', '--type', 'impossible_type', '{}')
    assert_fails('unpack_hex', '--type', 'impossible_type', '0201')
    assert_fails('pack_hex', '--type', 'action', '{"account": "Not A Name"}')
    assert_fails('unpack_hex', '--type', 'action', action_hex[:-2])
    assert_fails('unpack_hex', '--type', 'transaction', action_hex)
    assert_fails('unpack_hex', '00')

    # Bytes left after the value fail on every path.
    assert_fails('unpack_hex', '--type', 'uint16', '020100')
    assert_fails('unpack_hex', '--type', 'action', action_hex + '00')
    assert_fails('unpack_hex', '--type', 'transaction', trx_hex + '00')
    assert_fails('unpack_hex', trx_hex + '00')

    # An odd number of hex digits is rejected before any type is tried.
    for args in (['--type', 'uint16', '0201f'], ['0201f']):
        completed = runClio(['convert', 'unpack_hex', *args])
        assert completed.returncode != 0, (args, completed.stdout)
        assert completed.stdout == b'', (args, completed.stdout)
        assert b'Packed HEX has an odd number of digits' in completed.stderr, (args, completed.stderr)

def clio_retired_system_commands_test():
    """Test that `system claimrewards` and `system newaccount` are no longer subcommands"""
    for retired in (['claimrewards', 'producer'], ['newaccount', 'creator', 'name', 'key']):
        completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', 'system', *retired],
                                   check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert completed.returncode != 0, f"system {retired[0]} should not parse"
        assert b'A subcommand is required' in completed.stdout + completed.stderr, completed


def clio_query_argument_errors_test():
    """Test that `get accounts` and `get block` reject bad arguments before contacting nodeop"""
    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', '-u', unboundNodeopUrl,
                                'get', 'accounts', 'sysio', 'NotAKey'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode != 0, "an authorizer that is no account, permission or key must fail"
    assert b"'NotAKey' is not an account, account@permission or public key" in completed.stderr, completed.stderr
    assert b'Failed http request' not in completed.stderr, completed.stderr

    for authorizer, message in (('', b"'' is not an account, account@permission or public key"),
                                ('@active', b"'@active' names no account")):
        completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', '-u', unboundNodeopUrl,
                                    'get', 'accounts', authorizer],
                                   check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert completed.returncode != 0, f"authorizer {authorizer!r} must fail"
        assert message in completed.stderr, completed.stderr
        assert b'Failed http request' not in completed.stderr, completed.stderr

    completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', '-u', unboundNodeopUrl,
                                'get', 'block', '1', '--header', '--header-state'],
                               check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert completed.returncode != 0, "--header-state excludes the other get block flags"
    assert b'Only one of the following flags can be set' in completed.stderr, completed.stderr
    assert b'Failed http request' not in completed.stderr, completed.stderr

class FakeNode:
    """A stand-in nodeop on the lease's plugin HTTP peer port serving `get_info` and the trace API's `get_actions` over
    a chain whose blocks each hold `actions_per_block` actions. Scans are capped as the trace API caps them: at
    `max_block_range` blocks, at `last_recorded`, and at the block where the actions reach `max_actions_per_response`.
    `configure` sets the chain for each case. `get_raw_code_and_abi` and `get_raw_abi` return the bytes in `wasm` and
    `abi` for any account. `replies` maps a path to the response it returns instead; `calls` lists every request as
    (path, body)."""

    def __init__(self):
        self.configure(head=0, last_recorded=0, max_block_range=1)
        self.wasm = b''
        self.abi = b''
        self.replies = {}
        self.calls = []
        node = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                body = self.rfile.read(int(self.headers.get('Content-Length') or 0))
                request = json.loads(body) if body else None
                node.calls.append((self.path, request))
                if self.path in node.replies:
                    response = node.replies[self.path]
                elif self.path == '/v1/chain/get_info':
                    response = {'head_block_num': node.head}
                elif self.path == '/v1/trace_api/get_actions':
                    node.requests.append(request)
                    response = node.get_actions(request)
                elif self.path == '/v1/chain/get_raw_code_and_abi':
                    response = {'account_name': request['account_name'],
                                'wasm': base64.b64encode(node.wasm).decode(),
                                'abi': base64.b64encode(node.abi).decode()}
                elif self.path == '/v1/chain/get_raw_abi':
                    response = {'account_name': request['account_name'], 'abi': base64.b64encode(node.abi).decode()}
                else:
                    self.send_response(404)
                    self.end_headers()
                    return
                payload = json.dumps(response).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *args):
                pass

        port = Utils.getPort(Utils.PortPluginHttpPeer)
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', port), Handler)
        self.url = f'http://127.0.0.1:{port}'
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def configure(self, head, last_recorded, max_block_range, actions_per_block=1, max_actions_per_response=10000):
        self.head = head
        self.last_recorded = last_recorded
        self.max_block_range = max_block_range
        self.actions_per_block = actions_per_block
        self.max_actions_per_response = max_actions_per_response
        self.requests = []

    def get_actions(self, request):
        start = request.get('block_num_start', 0)
        end = min(request.get('block_num_end', 2**32 - 1), start + self.max_block_range - 1)
        if self.last_recorded < start:
            return {'block_num_start': start, 'block_num_end': max(start - 1, 0), 'actions': []}
        end = min(end, self.last_recorded)
        actions = []
        for block in range(start, end + 1):
            actions += [{'block_num': block, 'index': i} for i in range(self.actions_per_block)]
            if len(actions) >= self.max_actions_per_response:
                end = block
                break
        return {'block_num_start': start, 'block_num_end': end, 'actions': actions}

    def close(self):
        self.server.shutdown()
        self.server.server_close()


def clio_trace_scan_window_test():
    """Test the block window of `get actions`: without --block-num-start, the most recent 1000 blocks up to the latest
    recorded block, however the node caps a scan; with it, the bounds as given"""
    def scan(fake, *args):
        completed = subprocess.run(['./programs/clio/clio', '--no-auto-kiod', '-u', fake.url, 'get', 'actions', *args],
                                   check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        assert completed.returncode == 0, completed.stderr
        return json.loads(completed.stdout)

    # (case, node settings, clio arguments, expected window, most trace requests)
    cases = [
        # 4 blocks of 3 actions reach the limit of 10, so each page holds 4 blocks.
        ('caught up, paged by a small range and the action limit',
         dict(head=2200, last_recorded=2200, max_block_range=30, actions_per_block=3, max_actions_per_response=10),
         [], (1201, 2200), 250),
        ('store behind inside the window: up to its last recorded block',
         dict(head=2200, last_recorded=1500, max_block_range=1000), [], (1201, 1500), 2),
        # One empty page, a binary search of one-block scans below block 1201, then the window.
        ('store a window or more behind: the window ends at its last recorded block',
         dict(head=2200, last_recorded=1100, max_block_range=1000), [], (101, 1100), 13),
        ('the window ends at --block-num-end',
         dict(head=2200, last_recorded=2200, max_block_range=1000), ['--block-num-end', '1500'], (501, 1500), 1),
        ('a chain shorter than the window: from block 0',
         dict(head=500, last_recorded=500, max_block_range=1000), [], (0, 500), 1),
        ('--block-num-start: the bounds as given',
         dict(head=2200, last_recorded=2200, max_block_range=1000), ['--block-num-start', '7', '--block-num-end', '9'],
         (7, 9), 1),
    ]
    fake = FakeNode()
    try:
        for case, settings, args, (start, end), most_requests in cases:
            fake.configure(**settings)
            result = scan(fake, *args)
            assert (result['block_num_start'], result['block_num_end']) == (start, end), \
                (case, result['block_num_start'], result['block_num_end'])
            per_block = settings.get('actions_per_block', 1)
            expected = [(block, i) for block in range(start, end + 1) for i in range(per_block)]
            assert [(a['block_num'], a['index']) for a in result['actions']] == expected, case
            if args[:1] == ['--block-num-start']:
                assert [(r['block_num_start'], r['block_num_end']) for r in fake.requests] == [(7, 9)], \
                    (case, fake.requests)
            assert len(fake.requests) <= most_requests, (case, len(fake.requests))
    finally:
        fake.close()

def clio_get_code_abi_save_test():
    """Test that `get code` and `get abi` save the node's WASM and ABI, and exit non-zero naming a file they cannot
    open, write or close"""
    abi = {'version': 'sysio::abi/1.2',
           'structs': [{'name': 'greet', 'base': '', 'fields': [{'name': 'who', 'type': 'name'}]}],
           'actions': [{'name': 'greet', 'type': 'greet', 'ricardian_contract': ''}]}
    packed = runClio(['convert', 'pack_hex', '--type', 'abi_def', json.dumps(abi)])
    assert packed.returncode == 0, packed.stderr

    def get(*args):
        return runClio(['-u', fake.url, 'get', *args])

    def assert_saved_abi(path):
        saved = json.loads(Path(path).read_text())
        assert {key: saved[key] for key in abi} == abi, saved

    def assert_save_fails(completed, message):
        assert completed.returncode != 0, completed.stdout
        assert message.encode() in completed.stderr, completed.stderr

    fake = FakeNode()
    # Every byte value, so a text-mode or truncated write shows.
    fake.wasm = b'\x00asm\x01\x00\x00\x00' + bytes(range(256))
    fake.abi = bytes.fromhex(json.loads(packed.stdout))
    try:
        with tempfile.TemporaryDirectory() as tmp:
            wasm_path, abi_path = os.path.join(tmp, 'a.wasm'), os.path.join(tmp, 'a.abi')
            completed = get('code', 'hello', '-c', wasm_path, '-a', abi_path)
            assert completed.returncode == 0, completed.stderr
            assert Path(wasm_path).read_bytes() == fake.wasm
            assert_saved_abi(abi_path)

            abi_only_path = os.path.join(tmp, 'b.abi')
            completed = get('abi', 'hello', '-f', abi_only_path)
            assert completed.returncode == 0, completed.stderr
            assert_saved_abi(abi_only_path)

            # A missing parent directory.
            missing = os.path.join(tmp, 'missing')
            assert_save_fails(get('code', 'hello', '-c', f'{missing}/a.wasm', '-a', f'{missing}/a.abi'),
                              f'ERROR: Unable to open {missing}/a.wasm for writing')
            assert_save_fails(get('abi', 'hello', '-f', os.path.join(missing, 'b.abi')),
                              f'ERROR: Unable to open {missing}/b.abi for writing')
            assert not os.path.exists(missing)

            # One of two files fails: the WASM is saved, the ABI is not.
            wasm_path = os.path.join(tmp, 'c.wasm')
            assert_save_fails(get('code', 'hello', '-c', wasm_path, '-a', os.path.join(missing, 'c.abi')),
                              f'ERROR: Unable to open {missing}/c.abi for writing')
            assert Path(wasm_path).read_bytes() == fake.wasm

            # The WASM fails: the command stops before the ABI.
            abi_path = os.path.join(tmp, 'd.abi')
            assert_save_fails(get('code', 'hello', '-c', os.path.join(missing, 'd.wasm'), '-a', abi_path),
                              f'ERROR: Unable to open {missing}/d.wasm for writing')
            assert not os.path.exists(abi_path)

        # A full device opens, and the write fails when the file is flushed and closed.
        if os.path.exists('/dev/full'):
            assert_save_fails(get('code', 'hello', '-c', '/dev/full'), 'ERROR: Unable to write /dev/full')
            assert_save_fails(get('code', 'hello', '-a', '/dev/full'), 'ERROR: Unable to write /dev/full')
            assert_save_fails(get('abi', 'hello', '-f', '/dev/full'), 'ERROR: Unable to write /dev/full')
    finally:
        fake.close()

def fakeChainInfo():
    """A `get_info` reply with the fields clio needs to build a transaction"""
    return {'chain_id': 'cf057bbfb72640471fd910bcb67639c22df9f92470936cddc1ade0e2f2e7dc4f',
            'head_block_num': 10, 'head_block_time': '2030-01-01T00:00:00.000',
            'last_irreversible_block_num': 9, 'last_irreversible_block_id': '00000009' + '0' * 56}


def clio_multisig_review_fields_test():
    """Test that `multisig review` prints the transaction id of the packed transaction and its own fields whatever else
    the proposal row holds, and refuses a row whose bytes or stored hash do not match that id"""
    msig_abi = os.path.abspath('contracts/sysio.msig/sysio.msig.abi')
    packed = runClio(['convert', 'pack_transaction', json.dumps({
        'expiration': '2030-01-02T00:00:00', 'ref_block_num': 0, 'ref_block_prefix': 0, 'max_net_usage_words': 0,
        'max_cpu_usage_ms': 0, 'delay_sec': 0, 'context_free_actions': [], 'transaction_extensions': [],
        # sysio.msig::invalidate, whose data is the account name alice
        'actions': [{'account': 'sysio.msig', 'name': 'invalidate', 'data': '0000000000855c34',
                     'authorization': [{'actor': 'alice', 'permission': 'active'}]}]})])
    assert packed.returncode == 0, packed.stderr
    packed_trx = json.loads(packed.stdout)['packed_trx']
    trx_id = hashlib.sha256(bytes.fromhex(packed_trx)).hexdigest()
    row = {'proposal_name': 'prop', 'packed_transaction': packed_trx, 'earliest_exec_time': None, 'chunk_count': 0,
           'total_size': len(packed_trx) // 2, 'trx_hash': trx_id}

    fake = FakeNode()
    fake.replies['/v1/chain/get_info'] = fakeChainInfo()

    def review(returned_row):
        fake.replies['/v1/chain/send_read_only_transaction'] = {
            'processed': {'action_traces': [{'return_value_data': returned_row}]}}
        return runClio(['-u', fake.url, '--abi-file', f'sysio.msig:{msig_abi}', 'multisig', 'review', 'bob', 'prop'])

    try:
        completed = review(row)
        assert completed.returncode == 0, completed.stderr
        expected = completed.stdout
        printed = json.loads(expected)
        assert printed['proposer'] == 'bob' and printed['transaction_id'] == trx_id, printed
        assert printed['transaction']['actions'][0]['data'] == {'account': 'alice'}, printed
        assert {key: printed[key] for key in row} == row, printed
        assert set(printed) == set(row) | {'proposer', 'transaction_id', 'transaction'}, printed

        # Other fields of the row, before or after the known ones, change nothing.
        extra = {'transaction_id': 'ab' * 32, 'proposer': 'carol', 'transaction': {'actions': []},
                 'approvals': [{'level': {'actor': 'alice', 'permission': 'active'}, 'status': 'approved'}]}
        for returned_row in ({**extra, **row}, {**row, **extra}):
            completed = review(returned_row)
            assert completed.returncode == 0, completed.stderr
            assert completed.stdout == expected, completed.stdout

        for case, changed in (('a byte after the transaction', {'packed_transaction': packed_trx + '00'}),
                              ('another stored hash', {'trx_hash': 'ab' * 32}),
                              ('a stored hash with a byte after it', {'trx_hash': trx_id + '00'})):
            completed = review({**row, **changed})
            assert completed.returncode != 0, case
            assert completed.stdout == b'', (case, completed.stdout)
            assert b'does not match its transaction id ' + trx_id.encode() in completed.stderr, (case, completed.stderr)
    finally:
        fake.close()


def clio_code_permission_confirm_test():
    """Test that `set account permission --add-code` and `--remove-code` print the resulting authority, ask before
    signing when stdin and stderr are terminals, and do not ask otherwise or under --yes"""
    system_abi = os.path.abspath('contracts/sysio.system/sysio.system.abi')
    key = 'SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV'
    unpacked_key = 'PUB_K1_6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5BoDq63'
    code_account = {'permission': {'actor': 'alice', 'permission': 'sysio.code'}, 'weight': 1}
    bob_account = {'permission': {'actor': 'bob', 'permission': 'active'}, 'weight': 1}

    def permission(name, parent, threshold, keys, accounts):
        return {'perm_name': name, 'parent': parent,
                'required_auth': {'threshold': threshold, 'keys': keys, 'accounts': accounts}}

    fake = FakeNode()
    fake.replies['/v1/chain/get_info'] = fakeChainInfo()
    fake.replies['/v1/chain/get_account'] = {'account_name': 'alice', 'permissions': [
        permission('active', 'owner', 2, [{'key': key, 'weight': 2}], [bob_account]),
        permission('both', 'active', 1, [{'key': key, 'weight': 1}], [code_account]),
        permission('low', 'active', 2, [{'key': key, 'weight': 2}], [code_account]),
        permission('codeonly', 'active', 1, [], [code_account])]}
    fake.replies['/v1/chain/send_transaction2'] = {
        'transaction_id': 'ab' * 32,
        'processed': {'id': 'ab' * 32, 'receipt': {'status': 'executed'}, 'net_usage': 0, 'total_cpu_usage_us': 0,
                      'action_traces': []}}

    def set_code(*args, answer=None, stderr_terminal=True):
        """Run the command with `answer` typed on a terminal, or without a terminal when it is None. A command that
        waits for an answer it never gets fails the test after the timeout."""
        fake.calls.clear()
        # The wallet URL is the fake node too, so a signing request would show in `calls`.
        cmd = ['./programs/clio/clio', '--no-auto-kiod', '-u', fake.url, '--wallet-url', fake.url,
               'set', 'account', 'permission', 'alice', *args]
        if answer is None:
            return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
        keyboard, stdin = pty.openpty()
        screen, stderr = pty.openpty()
        tty.setraw(stderr)  # keeps newlines as written
        try:
            os.write(keyboard, answer.encode())
            completed = subprocess.run(cmd, stdin=stdin, stdout=subprocess.PIPE,
                                       stderr=stderr if stderr_terminal else subprocess.PIPE, text=True, timeout=60)
        finally:
            for fd in (keyboard, stdin, stderr):
                os.close(fd)
            shown = b''
            try:
                while chunk := os.read(screen, 4096):
                    shown += chunk
            except OSError:  # Linux reports the closed terminal as an error
                pass
            os.close(screen)
        if stderr_terminal:
            completed.stderr = shown.decode()
        return completed

    def sent_action():
        """The name and decoded data of the only action sent"""
        sent = [body for path, body in fake.calls if path == '/v1/chain/send_transaction2']
        assert len(sent) == 1, fake.calls
        unpacked = runClio(['--abi-file', f'sysio:{system_abi}', 'convert', 'unpack_transaction',
                            '--unpack-action-data', json.dumps(sent[0]['transaction'])])
        assert unpacked.returncode == 0, unpacked.stderr
        action, = json.loads(unpacked.stdout)['actions']
        return action['name'], action['data']

    prompt = 'Continue? [y/N]'
    # (case, arguments, printed authority, action sent, its authority)
    cases = [
        ('add to an authority', ['active', '--add-code'],
         f"""the one returned by {fake.url}:
   parent: owner
   threshold: 2
   keys:
      2 {key}
   accounts:
    + 2 alice@sysio.code
      1 bob@active
""", 'updateauth', {'threshold': 2, 'keys': [{'key': unpacked_key, 'weight': 2}],
                    'accounts': [{**code_account, 'weight': 2}, bob_account]}),
        ('raise the weight', ['low', '--add-code'],
         f"""the one returned by {fake.url}:
   parent: active
   threshold: 2
   keys:
      2 {key}
   accounts:
    - 1 alice@sysio.code
    + 2 alice@sysio.code
""", 'updateauth', {'threshold': 2, 'keys': [{'key': unpacked_key, 'weight': 2}],
                    'accounts': [{**code_account, 'weight': 2}]}),
        ('a permission the node does not list', ['fresh', '--add-code'],
         f"""'alice@fresh', a permission not listed by {fake.url}:
   parent: active
   threshold: 1
   keys:
   accounts:
    + 1 alice@sysio.code
""", 'updateauth', {'threshold': 1, 'keys': [], 'accounts': [code_account]}),
        ('remove from an authority', ['both', '--remove-code'],
         f"""the one returned by {fake.url}:
   parent: active
   threshold: 1
   keys:
      1 {key}
   accounts:
    - 1 alice@sysio.code
""", 'updateauth', {'threshold': 1, 'keys': [{'key': unpacked_key, 'weight': 1}],
                    'accounts': []}),
        ('remove the only entry', ['codeonly', '--remove-code'],
         f"The authority of 'alice@codeonly' returned by {fake.url} holds only 'alice@sysio.code'. "
         "The permission will be deleted.\n", 'deleteauth', None),
    ]

    def assert_sent(case, completed, shown, action, authority):
        assert completed.returncode == 0, (case, completed.stderr)
        assert shown in completed.stderr, (case, completed.stderr)
        name, data = sent_action()
        assert name == action, (case, name)
        assert data['account'] == 'alice', (case, data)
        assert data.get('auth') == authority, (case, data)

    try:
        for case, args, shown, action, authority in cases:
            # Refused, or the end of input: nothing but the account was requested, from the node or the wallet.
            for answer in ('n\n', '\n', 'yy\n', '\x04'):
                completed = set_code(*args, answer=answer)
                assert completed.returncode != 0, (case, answer, completed.stderr)
                assert shown + prompt in completed.stderr, (case, answer, completed.stderr)
                assert 'nothing was signed or sent' in completed.stderr, (case, answer, completed.stderr)
                assert [path for path, _ in fake.calls] == ['/v1/chain/get_account'], (case, answer, fake.calls)

            for answer in ('y\n', 'YES\n'):
                completed = set_code(*args, '-s', answer=answer)
                assert_sent(case, completed, shown + prompt, action, authority)

            # Without a terminal, with stderr captured, and under --yes: printed, not asked. stdout holds only the
            # JSON result.
            for options, terminal in (([], {}),
                                      ([], {'answer': '', 'stderr_terminal': False}),
                                      (['--yes'], {'answer': ''})):
                completed = set_code(*args, '-s', '-j', *options, **terminal)
                assert_sent(case, completed, shown, action, authority)
                assert prompt not in completed.stderr, (case, completed.stderr)
                assert json.loads(completed.stdout) == fake.replies['/v1/chain/send_transaction2'], completed.stdout
    finally:
        fake.close()

nodeop_help_test()

clio_help_test(['--help'])
clio_help_test(['system', '--help'])
clio_help_test(['version', '--help'])
clio_help_test(['wallet', '--help'])
clio_zsh_completion_test()

cli11_bugfix_test()

cli11_optional_option_arg_test()
clio_sign_test()
clio_zlib_packed_trx_test()

clio_convert_name_test()
clio_convert_wasm_to_hash_test()
clio_convert_hex_test()
clio_get_block_info_range_test()
clio_retired_system_commands_test()
clio_query_argument_errors_test()
clio_trace_scan_window_test()
clio_get_code_abi_save_test()
clio_multisig_review_fields_test()
clio_code_permission_confirm_test()

clio_abi_file_test()
clio_protobuf_abi_test()
abi_file_with_nodeop_test()

errorCode = 0 if testSuccessful else 1
exit(errorCode)
