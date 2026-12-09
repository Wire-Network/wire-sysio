#!/usr/bin/env python3

import json
import os
import shutil
import time
import unittest
import socket
import re
import shlex
import argparse
import sys
import signal
from pathlib import Path

from TestHarness import Account, Node, TestHelper, Utils, WalletMgr, ReturnType

# The largest limit get_subjective_bills accepts: subjective_bills::max_limit in producer_plugin.
SUBJECTIVE_BILLS_MAX_LIMIT = 1000

class HttpCategoryConfig:
    categories = ["chain_ro", "chain_rw", "db_size", "net_ro", "net_rw", "producer_ro",
                  "producer_rw", "snapshot", "trace_api", "prometheus", "test_control"]
    def __init__(self, use_category: bool):
        self.default_port = int(TestHelper.DEFAULT_PORT)  # Read here, not in the class body: --help takes no lease.
        if use_category:
            self.ports = dict(zip(HttpCategoryConfig.categories, range(
                self.default_port, self.default_port+len(HttpCategoryConfig.categories))))
        else:
            self.ports = None

    def nodeopArgs(self):
        if not self.ports:
            return ""
        args = list(map(
            lambda item: f"--http-category-address {item[0]},{TestHelper.LOCAL_HOST}:{item[1]}", self.ports.items()))

        # at this moment, clio cannot handle split api endpoints, put all these categories in the same default endpoint
        clio_categories = ["chain_rw",
                            "producer_ro", "producer_rw", "trace_api"]
        args += list(map(
            lambda item: f"--http-category-address {item},{TestHelper.LOCAL_HOST}:{self.default_port}", clio_categories))

        return " ".join(["--http-server-address http-category-address"] + args)

    def port(self, category: str):
        return self.ports[category] if self.ports else self.default_port


class PluginHttpTest(unittest.TestCase):
    sleep_s = 2
    node_id = 1
    data_dir = Path(Utils.getNodeDataDir(node_id))
    config_dir = Path(Utils.getNodeConfigDir(node_id))
    empty_content_dict = {}
    http_post_invalid_param = '{invalid}'
    SYSIO_ACCT_PRIVATE_DEFAULT_KEY = "5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3"
    SYSIO_ACCT_PUBLIC_DEFAULT_KEY = "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV"

    def endpoint(self, category: str):
        return f'http://{self.nodeop.host}:{category_config.port(category)}'

    # make a fresh data dir
    def createDataDir(self):
        if self.data_dir.exists():
            shutil.rmtree(self.data_dir)
        self.data_dir.mkdir(parents=True)

    # make a fresh config dir
    def createConfigDir(self):
        if self.config_dir.exists():
            shutil.rmtree(self.config_dir)
        self.config_dir.mkdir()

   # kill nodeop. kiod shuts down automatically
    def killNodes(self):
        self.nodeop.kill(signal.SIGTERM)

    # clean up dirs
    def cleanEnv(self) :
        if self.data_dir.exists():
            shutil.rmtree(Utils.DataPath)
        if self.config_dir.exists():
            shutil.rmtree(self.config_dir)
        time.sleep(self.sleep_s)

    # start kiod and nodeop
    def startEnv(self) :
        self.createDataDir(self)
        self.createConfigDir(self)
        self.kiod.launch()
        p2pEndpoint = f"{TestHelper.LOCAL_HOST}:{Utils.getPort(Utils.PortP2P)}"
        httpServerAddressArg = "" if category_config.ports else (
            f"--http-server-address {TestHelper.LOCAL_HOST}:{TestHelper.DEFAULT_PORT} ")
        plugin_names = ["trace_api_plugin", "test_control_api_plugin", "test_control_plugin", "net_plugin",
                        "net_api_plugin", "producer_plugin", "producer_api_plugin", "chain_api_plugin",
                        "http_plugin", "db_size_api_plugin", "prometheus_plugin"]
        nodeop_plugins = "--plugin sysio::" +  " --plugin sysio::".join(plugin_names)
        nodeop_flags = (" --data-dir=%s --config-dir=%s --trace-dir=%s --access-control-allow-origin=%s "
                        "--signature-provider wire-1,wire,wire,SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV,KEY:5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3 "
                        "--contracts-console --http-validate-host=%s --verbose-http-errors --max-transaction-time -1 --abi-serializer-max-time-ms 30000 --http-max-response-time-ms 30000 "
                        "%s--p2p-listen-endpoint 0.0.0.0:%d --p2p-server-address %s "
                        "--p2p-peer-address %s --resource-monitor-not-shutdown-on-threshold-exceeded ") % (
                            self.data_dir, self.config_dir, self.data_dir, "\'*\'", "false",
                            httpServerAddressArg, Utils.getPort(Utils.PortP2P), p2pEndpoint, self.p2p_peer_endpoint)
        nodeop_flags += category_config.nodeopArgs()

        start_nodeop_cmd = ("%s -e -p sysio %s %s ") % (Utils.SysServerPath, nodeop_plugins, nodeop_flags)
        self.nodeop = Node(TestHelper.LOCAL_HOST, TestHelper.DEFAULT_PORT, self.node_id, self.data_dir, self.config_dir, shlex.split(start_nodeop_cmd), walletMgr=self.kiod)
        if not self.nodeop or not Utils.waitForBool(self.nodeop.checkPulse, timeout=15):
            Utils.Print("ERROR: node doesn't appear to be running...")
            self.assertTrue(False, msg="nodeop failed to start.")
        # wait for 2 block otherwise if the first block is received for TAPOS it will cause expired trx since it will be old
        self.nodeop.waitForBlock(2)

    def activateAllBuiltinProtocolFeatures(self):
        contract = "sysio.bios"
        contractDir = "libraries/testing/contracts/%s" % (contract)
        wasmFile = "%s.wasm" % (contract)
        abiFile = "%s.abi" % (contract)

        sysioAccount = Account("sysio")
        sysioAccount.ownerPrivateKey = sysioAccount.activePrivateKey = self.SYSIO_ACCT_PRIVATE_DEFAULT_KEY
        sysioAccount.ownerPublicKey = sysioAccount.activePublicKey = self.SYSIO_ACCT_PUBLIC_DEFAULT_KEY

        testWalletName = "test"
        walletAccounts = [sysioAccount]
        self.kiod.create(testWalletName, walletAccounts)

        retMap = self.nodeop.publishContract(sysioAccount, contractDir, wasmFile, abiFile, waitForTransBlock=True)

        self.nodeop.activateAllBuiltinProtocolFeature()

    # test all chain api
    def test_ChainApi(self) :
        resource = "chain"
        command = "get_info"
        endpoint=self.endpoint("chain_ro")

        # get_info without parameter with default chain_ro endpoint
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("server_version", ret_json["payload"])
        # get_info without parameter with an endpoint (catelog) other than chain_ro
        # get_info should work on any end point
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=self.endpoint("producer_ro"))
        self.assertIn("server_version", ret_json["payload"])
        # get_info with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("server_version", ret_json["payload"])
        # get_info with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # activate the builtin protocol features and get some useful data
        self.activateAllBuiltinProtocolFeatures()
        allProtocolFeatures = self.nodeop.getSupportedProtocolFeatures()
        allFeatureDigests = [d['feature_digest'] for d in allProtocolFeatures["payload"]]
        allFeatureCodenames = []
        for s in allProtocolFeatures["payload"]:
           if 'specification' in s and len(s['specification']) > 0 and 'name' in s['specification'][0] and s['specification'][0]['name'] == 'builtin_feature_codename':
              allFeatureCodenames.append(s['specification'][0]['value'])
        self.assertEqual(len(allFeatureDigests), len(allFeatureCodenames))

        # Actual expected activated features total
        ACT_FEATURE_CURRENT_EXPECTED_TOTAL = len(allFeatureCodenames)

        # get_consensus_parameters without parameter
        command = "get_consensus_parameters"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("chain_config", ret_json["payload"])
        self.assertIn("wasm_config", ret_json["payload"])
        # get_consensus_parameters with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("chain_config", ret_json["payload"])
        self.assertIn("wasm_config", ret_json["payload"])
        # get_consensus_parameters with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_activated_protocol_features without parameter
        command = "get_activated_protocol_features"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)

        # some extra debugging info
        activated_features = ret_json["payload"]["activated_protocol_features"]
        activated_names = [feature['specification'][0]['value'] for feature in activated_features]
        expected_names = allFeatureCodenames
        Utils.Print("activated_features={}".format(activated_features))
        Utils.Print("expected_names={}".format(expected_names))
        for n in expected_names:
            if n not in activated_names:
                Utils.Print("Missing feature: {}".format(n))

        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_activated_protocol_features with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)
        for index, _ in enumerate(ret_json["payload"]["activated_protocol_features"]):
            if index - 1 >= 0:
                self.assertTrue(ret_json["payload"]["activated_protocol_features"][index - 1]["activation_ordinal"] < ret_json["payload"]["activated_protocol_features"][index]["activation_ordinal"])

        # get_activated_protocol_features with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_activated_protocol_features with 1st param
        payload = {"lower_bound":1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL-1) # -1 since lower_bound=1
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_activated_protocol_features with 2nd param
        payload = {"upper_bound":1000}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_activated_protocol_features with 2nd param
        upper_bound_param = 7
        payload = {"upper_bound":upper_bound_param}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)
            self.assertTrue(dict_feature['activation_ordinal'] <= upper_bound_param)

        # get_activated_protocol_features with 3rd param
        payload = {"limit":1} # ignored by nodeop
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_activated_protocol_features with 3rd param to get expected full list of activated features
        payload = {"limit":ACT_FEATURE_CURRENT_EXPECTED_TOTAL} # ignored by nodeop
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)
        for feature in allFeatureCodenames:
            assert feature in str(ret_json["payload"]["activated_protocol_features"]), f"ERROR: Expected active feature \'{feature}\' not found in returned list."
        for digest in allFeatureDigests:
            assert digest in str(ret_json["payload"]["activated_protocol_features"]), f"ERROR: Expected active feature \'{feature}\' not found in returned list."

        # get_activated_protocol_features with 3rd param set extremely high
        payload = {"limit":999999} # ignored by nodeop
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_activated_protocol_features with 4th param
        payload = {"search_by_block_num":"true"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_activated_protocol_features with 5th param
        payload = {"reverse":"true"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        self.assertEqual(len(ret_json["payload"]["activated_protocol_features"]), ACT_FEATURE_CURRENT_EXPECTED_TOTAL)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)
        for index, _ in enumerate(ret_json["payload"]["activated_protocol_features"]):
            if index - 1 >= 0:
                self.assertTrue(ret_json["payload"]["activated_protocol_features"][index - 1]["activation_ordinal"] > ret_json["payload"]["activated_protocol_features"][index]["activation_ordinal"])

        # get_activated_protocol_features with valid parameter
        payload = {"lower_bound":1,
                   "upper_bound":1000,
                   "limit":10,
                   "search_by_block_num":"true",
                   "reverse":"true"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["activated_protocol_features"]), list)
        for dict_feature in ret_json["payload"]["activated_protocol_features"]:
            self.assertTrue(dict_feature['feature_digest'] in allFeatureDigests)

        # get_block with empty parameter
        command = "get_block"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with valid parameter
        payload = {"block_num_or_id":1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], 1)

        # get_raw_block with empty parameter
        command = "get_raw_block"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with valid parameter
        payload = {"block_num_or_id":1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertTrue("finality_mroot" in ret_json["payload"])

        # get_block_header with empty parameter
        command = "get_block_header"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with valid parameters
        payload = {"block_num_or_id":1, "include_extensions": True}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertTrue("id" in ret_json["payload"])
        self.assertTrue("signed_block_header" in ret_json["payload"])
        self.assertTrue("block_extensions" in ret_json["payload"])
        payload = {"block_num_or_id":1, "include_extensions": False}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertTrue("id" in ret_json["payload"])
        self.assertTrue("signed_block_header" in ret_json["payload"])
        self.assertFalse("block_extensions" in ret_json["payload"])

        # get_block_info with empty parameter
        command =  "get_block_info"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block_info with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block_info with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block_info with valid parameter
        payload = {"block_num":1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], 1)
        self.assertNotIn("transaction_ids", ret_json["payload"])
        self.assertNotIn("action_count", ret_json["payload"])
        # get_block_info with include_transactions: the genesis block carries no transactions
        payload = {"block_num":1, "include_transactions":True}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], 1)
        self.assertEqual(ret_json["payload"]["transaction_ids"], [])
        self.assertEqual(ret_json["payload"]["action_count"], 0)

        # get_block_header_state with empty parameter
        command = "get_block_header_state"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_block_header_state with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_block_header_state with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        self.nodeop.waitForNextBlock()
        # get_block_header_state with reversible block
        head_block_num = self.nodeop.getHeadBlockNum()
        payload = {"block_num_or_id":head_block_num}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], head_block_num)
        self.assertEqual(ret_json["payload"]["header"]["producer"], "sysio")
        # and by id
        ret_json = self.nodeop.processUrllibRequest(resource, command, {"block_num_or_id":ret_json["payload"]["id"]}, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], head_block_num)
        self.assertEqual(ret_json["payload"]["header"]["producer"], "sysio")
        # get_block_header_state with irreversible block
        lib_block_num = self.nodeop.getIrreversibleBlockNum()
        payload = {"block_num_or_id":lib_block_num}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], lib_block_num)
        self.assertEqual(ret_json["payload"]["header"]["producer"], "sysio")
        # and by id
        ret_json = self.nodeop.processUrllibRequest(resource, command, {"block_num_or_id":ret_json["payload"]["id"]}, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["block_num"], lib_block_num)
        self.assertEqual(ret_json["payload"]["header"]["producer"], "sysio")
        # get_block_header_state with block far in future
        payload = {"block_num_or_id":head_block_num+2000000}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3100002)
        #invalid num and invalid sha256
        payload = {"block_num_or_id":"spoon was here"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        self.assertEqual(ret_json["error"]["code"], 3010008)

        # get_account with empty parameter
        command = "get_account"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_account with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_account with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_account with valid parameter
        payload = {"account_name":"default"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_code with empty parameter
        command = "get_code"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_code with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_code with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_code with valid parameter
        payload = {"account_name":"default"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_code_hash with empty parameter
        command = "get_code_hash"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_code_hash with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_code_hash with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_code_hash with valid parameter
        payload = {"account_name":"default"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_abi with empty parameter
        command = "get_abi"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_abi with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_abi with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_abi with valid parameter
        payload = {"account_name":"default"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_raw_code_and_abi with empty parameter
        command = "get_raw_code_and_abi"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_raw_code_and_abi with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_raw_code_and_abi with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_raw_code_and_abi with valid parameter
        payload = {"account_name":"default"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_raw_abi with empty parameter
        command = "get_raw_abi"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_raw_abi with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_raw_abi with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_raw_abi with valid parameter
        payload = {"account_name":"default"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_table_rows with empty parameter
        command = "get_table_rows"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_table_rows with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_table_rows with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_table_rows with valid parameter
        payload = {"json":"true",
                   "code":"cancancan345",
                   "scope":"cancancan345",
                   "table":"vote",
                   "lower_bound":"0x0000000000000000D0F2A472A8EB6A57",
                   "upper_bound":"0xFFFFFFFFFFFFFFFFD0F2A472A8EB6A57"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_table_by_scope with empty parameter
        command = "get_table_by_scope"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_table_by_scope with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_table_by_scope with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_table_by_scope with valid parameter
        payload = {"code":"cancancan345",
                   "table":"vote",
                   "index_position":2,
                   "lower_bound":"0x0000000000000000D0F2A472A8EB6A57",
                   "upper_bound":"0xFFFFFFFFFFFFFFFFD0F2A472A8EB6A57"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # get_currency_balance with empty parameter
        command = "get_currency_balance"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_currency_balance with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_currency_balance with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_currency_balance with valid parameter
        payload = {"code":"sysio.token", "account":"unknown"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_currency_stats with empty parameter
        command = "get_currency_stats"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_currency_stats with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_currency_stats with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_currency_stats with valid parameter
        payload = {"code":"sysio.token","symbol":"SYS"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # get_producers with empty parameter
        command = "get_producers"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_producers with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_producers with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_producers with valid parameter
        payload = {"json":"true","lower_bound":""}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["rows"]), list)

        # get_producer_schedule with empty parameter
        command = "get_producer_schedule"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["active"]), dict)
        # get_producer_schedule with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]["active"]), dict)
        # get_producer_schedule with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # get_required_keys with empty parameter
        command = "get_required_keys"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_required_keys with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_required_keys with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_required_keys with valid parameter
        payload = {"ref_block_num":"100",
                   "ref_block_prefix": "137469861",
                   "expiration": "2020-09-25T06:28:49",
                   "scope":["initb", "initc"],
                   "actions": [{"code": "currency","type":"transfer","recipients": ["initb", "initc"],"authorization": [{"account": "initb", "permission": "active"}],"data":"000000000041934b000000008041934be803000000000000"}],
                   "signatures": [],
                   "authorizations": [],
                   "available_keys":["SYS4toFS3YXEQCkuuw1aqDLrtHim86Gz9u3hBdcBw5KNPZcursVHq",
                   "SYS7d9A3uLe6As66jzN8j44TXJUqJSK3bFjjEEqR4oTvNAB3iM9SA",
                   "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV"]}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # get_transaction_id with empty parameter
        command = "get_transaction_id"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_transaction_id with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_transaction_id with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_transaction_id with missing actions
        payload_no_actions = {"expiration":"2020-08-01T07:15:49",
                "ref_block_num": 34881,
                "ref_block_prefix":2972818865,
                "max_net_usage_words":0,
                "max_cpu_usage_ms":0,
                "delay_sec":0,
                "context_free_actions":[],
                "transaction_extensions": [],
                "signatures": ["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                "context_free_data": []}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload_no_actions)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_transaction_id with invalid actions
        payload_invalid_actions = {"expiration":"2020-08-01T07:15:49",
                "ref_block_num": 34881,
                "ref_block_prefix":2972818865,
                "max_net_usage_words":0,
                "max_cpu_usage_ms":0,
                "delay_sec":0,
                "context_free_actions":[],
                "actions":  "hello_world",
                "transaction_extensions": [],
                "signatures": ["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                "context_free_data": []}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload_invalid_actions)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_transaction_id with valid parameter
        payload = {"expiration":"2020-08-01T07:15:49",
                   "ref_block_num": 34881,
                   "ref_block_prefix":2972818865,
                   "max_net_usage_words":0,
                   "max_cpu_usage_ms":0,
                   "delay_sec":0,
                   "context_free_actions":[],
                   "actions":[{"account":"sysio.token","name": "transfer","authorization": [{"actor": "han","permission": "active"}],"data": "000000000000a6690000000000ea305501000000000000000453595300000000016d"}],
                   "transaction_extensions": [],
                   "signatures": ["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                   "context_free_data": []}
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual(ret_str, "\"9b807e8b37cfb9e30aa9d68f257b3170addf5805b8bd1df2455f8893977c9f85\"")
        # transaction that has hex_data
        payload_hex = {"expiration":"2020-08-01T07:15:49",
                "ref_block_num": 34881,
                "ref_block_prefix":2972818865,
                "max_net_usage_words":0,
                "max_cpu_usage_ms":0,
                "delay_sec":0,
                "context_free_actions":[],
                "actions":[{"account":"sysio.token","name": "transfer","authorization": [{"actor": "han","permission": "active"}],
                "data": "{\"entry\":774831,\"miner\":\"sysminer1111\",\"nonce\":139429}\"}",
                "hex_data": "000000000000a6690000000000ea305501000000000000000453595300000000016d"}],
                "transaction_extensions": [],
                "signatures": ["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                "context_free_data": []}
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload_hex, returnType=ReturnType.raw).decode('ascii')
        # verify the returned transaction id.
        self.assertEqual(ret_str, "\"9b807e8b37cfb9e30aa9d68f257b3170addf5805b8bd1df2455f8893977c9f85\"")

        # push_transaction with empty parameter
        command = "push_transaction"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # push_transaction with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # push_transaction with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # push_transaction with valid parameter
        payload = {"signatures":["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                   "compression": "true",
                   "packed_context_free_data": "context_free_data",
                   "packed_trx": "packed_trx"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # push_transactions with empty parameter
        command = "push_transactions"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # push_transactions with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # push_transactions with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # push_transactions with valid parameter
        payload = [{"signatures":["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                    "compression": "true",
                    "packed_context_free_data": "context_free_data",
                    "packed_trx": "packed_trx"}]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("transaction_id", ret_json["payload"][0])

        # send_transaction with empty parameter
        command = "send_transaction"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # send_transaction with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # send_transaction with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # send_transaction with valid parameter
        payload = {"signatures":["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                   "compression": "true",
                   "packed_context_free_data": "context_free_data",
                   "packed_trx": "packed_trx"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)


    # test all net api
    def test_NetApi(self) :
        resource = "net"
        endpoint=self.endpoint("net_rw")
        # connect with empty parameter
        command = "connect"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # connect with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # connect with incomplete content parameter
        payload = "localhost"
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 201)
        self.assertEqual(ret_json["payload"], 'invalid peer address')
        # connect with a port that is out of range or not a number
        for payload in ("localhost:65536", "localhost:99999:trx", "localhost:http:trx"):
            ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
            self.assertEqual(ret_json["code"], 201)
            self.assertEqual(ret_json["payload"], 'invalid peer address')
        payload = f"localhost:{Utils.getPort(Utils.PortP2P, 1)}"
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual("\"added connection\"", ret_str)

        # disconnect with empty parameter
        command = "disconnect"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # disconnect with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # disconnect with valid parameter
        payload = "localhost123"
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual("\"no known connection for host\"", ret_str)

        # status with empty parameter
        endpoint=self.endpoint("net_ro")
        command = "status"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # status with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # status with valid parameter
        payload = "localhost"
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual(ret_str, "\"connection not found: localhost\"")

        # connections with empty parameter
        command = "connections"
        ret_str = self.nodeop.processUrllibRequest(resource, command, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertIn(f"\"peer\":\"{self.p2p_peer_endpoint}\"", ret_str)
        # connections with empty content parameter
        ret_str = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertIn(f"\"peer\":\"{self.p2p_peer_endpoint}\"", ret_str)
        # connections with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

    # test all producer api
    def test_ProducerApi(self) :
        resource = "producer"
        endpoint=self.endpoint("producer_ro")

        # get_runtime_options with empty parameter
        command = "get_runtime_options"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("max_transaction_time", ret_json["payload"])
        # get_runtime_options with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("max_transaction_time", ret_json["payload"])
        # get_runtime_options with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # update_runtime_options with empty parameter
        endpoint=self.endpoint("producer_rw")
        command = "update_runtime_options"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # update_runtime_options with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # update_runtime_options with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # update_runtime_options with valid parameter
        payload = {"max_transaction_time":30,
                   "max_irreversible_block_age":1,
                   "cpu_effort_us":400000,
                   "subjective_cpu_leeway_us":0,
                   "greylist_limit":100}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn(ret_json["payload"]["result"], "ok")
        # restore runtime options to default values such that future tests are not impacted
        # by the modified values of last test (max_irreversible_block_age: 1 can make producer
        # plugin stuck in speculative mode)
        payload = {"max_transaction_time":499,
                   "max_irreversible_block_age":-1,
                   "cpu_effort_us":400000,
                   "subjective_cpu_leeway_us":31000,
                   "greylist_limit":1000}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn(ret_json["payload"]["result"], "ok")

        # add_greylist_accounts with empty parameter
        command = "add_greylist_accounts"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # add_greylist_accounts with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # add_greylist_accounts with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # add_greylist_accounts with valid parameter
        payload = {"accounts":["test1", "test2"]}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn(ret_json["payload"]["result"], "ok")

        # remove_greylist_accounts with empty parameter
        command = "remove_greylist_accounts"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # remove_greylist_accounts with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # remove_greylist_accounts with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # remove_greylist_accounts with valid parameter
        payload = {"accounts":["test1", "test2"]}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn(ret_json["payload"]["result"], "ok")

        # get_greylist with empty parameter
        endpoint=self.endpoint("producer_ro")
        command = "get_greylist"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("accounts", ret_json["payload"])
        # get_greylist with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("accounts", ret_json["payload"])
        # get_greylist with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # get_whitelist_blacklist with empty parameter
        command = "get_whitelist_blacklist"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("actor_whitelist", ret_json["payload"])
        self.assertIn("actor_blacklist", ret_json["payload"])
        self.assertIn("contract_whitelist", ret_json["payload"])
        self.assertIn("contract_blacklist", ret_json["payload"])
        self.assertIn("action_blacklist", ret_json["payload"])
        self.assertIn("key_blacklist", ret_json["payload"])
        # get_whitelist_blacklist with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("actor_whitelist", ret_json["payload"])
        self.assertIn("actor_blacklist", ret_json["payload"])
        self.assertIn("contract_whitelist", ret_json["payload"])
        self.assertIn("contract_blacklist", ret_json["payload"])
        self.assertIn("action_blacklist", ret_json["payload"])
        self.assertIn("key_blacklist", ret_json["payload"])
        # get_whitelist_blacklist with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # set_whitelist_blacklist with empty parameter
        endpoint=self.endpoint("producer_rw")
        command = "set_whitelist_blacklist"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # set_whitelist_blacklist with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # set_whitelist_blacklist with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # set_whitelist_blacklist with valid parameter
        payload = {"actor_whitelist":["test2"],
                   "actor_blacklist":["test3"],
                   "contract_whitelist":["test4"],
                   "contract_blacklist":["test5"],
                   "action_blacklist":[],
                   "key_blacklist":[]}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn(ret_json["payload"]["result"], "ok")

        # get_integrity_hash with empty parameter
        endpoint=self.endpoint("producer_rw")
        command = "get_integrity_hash"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("head_block_id", ret_json["payload"])
        self.assertIn("integrity_hash", ret_json["payload"])
        # get_integrity_hash with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("head_block_id", ret_json["payload"])
        self.assertIn("integrity_hash", ret_json["payload"])
        # get_integrity_hash with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # create_snapshot with empty parameter
        endpoint=self.endpoint("snapshot")
        command = "create_snapshot"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("head_block_id", ret_json["payload"])
        self.assertIn("snapshot_name", ret_json["payload"])

        # get_scheduled_protocol_feature_activations with empty parameter
        endpoint=self.endpoint("producer_ro")
        command = "get_scheduled_protocol_feature_activations"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("protocol_features_to_activate", ret_json["payload"])
        # get_scheduled_protocol_feature_activations with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("protocol_features_to_activate", ret_json["payload"])
        # get_scheduled_protocol_feature_activations with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # schedule_protocol_feature_activations with empty parameter
        endpoint=self.endpoint("producer_rw")
        command = "schedule_protocol_feature_activations"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # schedule_protocol_feature_activations with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # schedule_protocol_feature_activations with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # schedule_protocol_feature_activations with valid parameter
        payload = {"protocol_features_to_activate":[]}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn(ret_json["payload"]["result"], "ok")

        # get_supported_protocol_features with empty parameter
        endpoint=self.endpoint("producer_ro")
        command = "get_supported_protocol_features"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("feature_digest", ret_json["payload"][0])
        self.assertIn("subjective_restrictions", ret_json["payload"][0])
        # get_supported_protocol_features with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("feature_digest", ret_json["payload"][0])
        self.assertIn("subjective_restrictions", ret_json["payload"][0])
        # get_supported_protocol_features with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_supported_protocol_features with 1st parameter
        payload = {"exclude_disabled":"true"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("feature_digest", ret_json["payload"][0])
        self.assertIn("subjective_restrictions", ret_json["payload"][0])
        # get_supported_protocol_features with 2nd parameter
        payload = {"exclude_unactivatable":"true"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("feature_digest", ret_json["payload"][0])
        self.assertIn("subjective_restrictions", ret_json["payload"][0])
        # get_supported_protocol_features with valid parameter
        payload = {"exclude_disabled":"true", "exclude_unactivatable":"true"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("feature_digest", ret_json["payload"][0])
        self.assertIn("subjective_restrictions", ret_json["payload"][0])

        # get_unapplied_transactions with empty parameter
        command = "get_unapplied_transactions"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("unapplied_size", ret_json["payload"])
        self.assertIn("queued_size", ret_json["payload"])
        # get_unapplied_transactions with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("unapplied_size", ret_json["payload"])
        self.assertIn("queued_size", ret_json["payload"])
        # get_unapplied_transactions with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_unapplied_transactions with valid parameter
        payload = {"lower_bound":"", "limit":1, "time_limit_ms":500}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("unapplied_trxs", ret_json["payload"])
        self.assertIn("queued_trxs", ret_json["payload"])

        # get_subjective_bills with empty parameter
        command = "get_subjective_bills"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("disabled", ret_json["payload"])
        self.assertIn("cpu_allowed_us", ret_json["payload"])
        self.assertIn("net_allowed_bytes", ret_json["payload"])
        self.assertIn("total", ret_json["payload"])
        self.assertIn("bills", ret_json["payload"])
        # get_subjective_bills with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("total", ret_json["payload"])
        self.assertIn("bills", ret_json["payload"])
        # get_subjective_bills with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # get_subjective_bills with valid parameter
        payload = {"limit":1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("bills", ret_json["payload"])
        self.assertLessEqual(len(ret_json["payload"]["bills"]), 1)
        # get_subjective_bills with a null limit, which is the default limit
        payload = {"limit":None}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("bills", ret_json["payload"])
        # get_subjective_bills with the largest limit, and with one above it
        payload = {"limit":SUBJECTIVE_BILLS_MAX_LIMIT}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertIn("bills", ret_json["payload"])
        payload = {"limit":SUBJECTIVE_BILLS_MAX_LIMIT + 1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # place pause and resume tests at the end such that they are not impacted
        # by update_runtime_options

        endpoint=self.endpoint("producer_rw") # pause and resume are in producer_rw category
        # pause with empty parameter
        command = "pause"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["result"], "ok")
        # pause with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["result"], "ok")
        # pause with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # resume with empty parameter
        command = "resume"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["result"], "ok")
        # resume with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["payload"]["result"], "ok")
        # resume with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        endpoint=self.endpoint("producer_ro")
        # paused with empty parameter
        command = "paused"
        ret_str = self.nodeop.processUrllibRequest(resource, command, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual(ret_str, "false")
        # paused with empty content parameter
        ret_str = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual(ret_str, "false")
        # paused with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

    # test all wallet api
    def test_WalletApi(self) :
        endpoint = self.base_wallet_cmd_str
        resource = "wallet"

        # set_timeout with empty parameter
        command = "set_timeout"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # set_timeout with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # set_timeout with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # set_timeout with valid parameter
        payload = "1234567"
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual("{}", ret_str)

        # sign_transaction with empty parameter
        command = "sign_transaction"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # sign_transaction with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # sign_transaction with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # sign_transaction with valid parameter
        signed_transaction = {"expiration":"2020-08-01T07:15:49",
                              "ref_block_num": 34881,
                              "ref_block_prefix":2972818865,
                              "max_net_usage_words":0,
                              "max_cpu_usage_ms":0,
                              "delay_sec":0,
                              "context_free_actions":[],
                              "actions": [],
                              "transaction_extensions": [],
                              "signatures": ["SIG_K1_KeqfqiZu1GwUxQb7jzK9Fdks6HFaVBQ9AJtCZZj56eG9qGgvVMVtx8EerBdnzrhFoX437sgwtojf2gfz6S516Ty7c22oEp"],
                              "context_free_data": []}
        payload = [signed_transaction,
                   ["SYS696giL6VxeJhtEgKtWPK8aQeT8YXNjw2a7vE5wHunffhfa5QSQ"],
                   "cf057bbfb72640471fd910bcb67639c22df9f92470936cddc1ade0e2f2e7dc4f"]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        self.assertEqual(ret_json["error"]["code"], 3120004)

        # create with empty parameter
        command = "create"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # create with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # create with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        self.assertEqual(ret_json["error"]["code"], 3120000)
        # create with valid parameter
        payload = "test1"
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertTrue( ret_str)

        # open with empty parameter
        command = "open"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # open with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # create with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        self.assertEqual(ret_json["error"]["code"], 3120000)
        # create with valid parameter
        payload = "fakeacct"
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # lock_all with empty parameter
        command = "lock_all"
        ret_str = self.nodeop.processUrllibRequest(resource, command, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual("{}", ret_str)
        # lock_all with empty content parameter
        ret_str = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertEqual("{}", ret_str)
        # lock_all with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # lock with empty parameter
        command = "lock"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # lock with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # lock with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        self.assertEqual(ret_json["error"]["code"], 3120002)
        # lock with valid parameter
        payload = {"name":"auser"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

        # unlock with empty parameter
        command = "unlock"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # unlock with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # unlock with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # unlock with valid parameter
        payload = ["auser", "nopassword"]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # import_key with empty parameter
        command = "import_key"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # import_key with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # import_key with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # import_key with valid parameter
        payload = ["auser", "nokey"]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # remove_key with empty parameter
        command = "remove_key"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # remove_key with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # remove_key with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # remove_key with valid parameter
        payload = ["auser", "none", "none"]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # create_key with empty parameter
        command = "create_key"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # create_key with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # create_key with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # create_key with valid parameter
        payload = ["auser", "none"]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # list_wallets with empty parameter
        command = "list_wallets"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]), list)
        # list_wallets with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(type(ret_json["payload"]), list)
        # list_wallets with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

        # list_keys with empty parameter
        command = "list_keys"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # list_keys with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # list_keys with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # list_keys with valid parameter
        payload = ["auser", "unknownkey"]
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)

        # get_public_keys with empty parameter
        command = "get_public_keys"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        # get_public_keys with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 500)
        # list_wallets with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)

    # test all test control api
    def test_TestControlApi(self) :
        resource = "test_control"
        endpoint = self.endpoint("test_control")
        # kill_node_on_producer with empty parameter
        command = "kill_node_on_producer"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # kill_node_on_producer with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # kill_node_on_producer with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        self.assertEqual(ret_json["error"]["code"], 3200006)
        # kill_node_on_producer with valid parameter
        payload = {"name":"auser", "where_in_sequence":12, "based_on_lib":"true"}
        ret_str = self.nodeop.processUrllibRequest(resource, command, payload, returnType=ReturnType.raw, endpoint=endpoint).decode('ascii')
        self.assertIn("{}", ret_str)

    # test all trace api
    def test_TraceApi(self) :
        resource = "trace_api"
        endpoint = self.endpoint(resource)
        # get_block with empty parameter
        command = "get_block"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)
        # get_block with valid parameter
        payload = {"block_num":1}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 404)
        self.assertEqual(ret_json["error"]["code"], 0)

        # get_transaction_trace with empty parameter
        command = "get_transaction_trace"
        ret_json = self.nodeop.processUrllibRequest(resource, command)
        self.assertEqual(ret_json["code"], 400)
        # get_transaction_trace with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict)
        self.assertEqual(ret_json["code"], 400)
        # get_transaction_trace with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param)
        self.assertEqual(ret_json["code"], 400)
        # get_transaction_trace with syntactically correct id parameter, but random id, so should return 404 (not found)
        payload = {"id":"f6e325a524e0d75c2275e7d9c2d9e065a38760c29b1d0471a75ccde650ef26d6"}
        ret_json = self.nodeop.processUrllibRequest(resource, command, payload)
        self.assertEqual(ret_json["code"], 404)
        self.assertEqual(ret_json["error"]["code"], 0)

    # test all db_size api
    def test_DbSizeApi(self) :
        resource = "db_size"
        endpoint = self.endpoint(resource)
        # get with empty parameter
        command = "get"
        ret_json = self.nodeop.processUrllibRequest(resource, command, endpoint=endpoint)
        self.assertIn("free_bytes", ret_json["payload"])
        self.assertIn("used_bytes", ret_json["payload"])
        self.assertIn("size", ret_json["payload"])
        self.assertIn("indices", ret_json["payload"])
        # get with empty content parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.empty_content_dict, endpoint=endpoint)
        self.assertIn("free_bytes", ret_json["payload"])
        self.assertIn("used_bytes", ret_json["payload"])
        self.assertIn("size", ret_json["payload"])
        self.assertIn("indices", ret_json["payload"])
        # get with invalid parameter
        ret_json = self.nodeop.processUrllibRequest(resource, command, self.http_post_invalid_param, endpoint=endpoint)
        self.assertEqual(ret_json["code"], 400)

    # test prometheus api
    def test_prometheusApi(self) :
        resource = "prometheus"
        command = "metrics"
        endpoint = self.endpoint(resource)
        ret_text = self.nodeop.processUrllibRequest(resource, command, returnType = ReturnType.raw, method="GET", endpoint=endpoint).decode()
        # filter out all empty lines or lines starting with '#'
        data_lines = filter(lambda line: len(line) > 0 and line[0]!='#', ret_text.split('\n'))
        # convert each line into a key value pair and then construct a dictionay out of all the pairs
        metrics = dict(map(lambda line: tuple(line.split(' ')), data_lines))

        self.assertTrue(int(metrics["nodeop_head_block_num"]) > 1)
        self.assertTrue(int(metrics["nodeop_blocks_produced"]) > 1)
        self.assertTrue(int(metrics["nodeop_last_irreversible"]) > 1)

        ret = self.nodeop.processUrllibRequest(resource, "m", returnType = ReturnType.raw, method="GET", silentErrors= True, endpoint=endpoint)
        self.assertTrue(ret == 404)

    def test_multipleRequests(self):
        """Test keep-alive ability of HTTP plugin.  Handle multiple requests in a single session"""
        host = self.nodeop.host
        port = category_config.port("chain_ro")
        addr = (host, port)
        body1 = '{ "block_num_or_id": "1" }\r\n'
        body2 = '{ "block_num_or_id": "2" }\r\n'
        body3 = '{ "block_num_or_id": "3" }\r\n'
        api_call = "/v1/chain/get_block"
        req1 = Utils.makeHTTPReqStr(host, str(port), api_call, body1, True)
        req2 = Utils.makeHTTPReqStr(host, str(port), api_call, body2, True)
        req3 = Utils.makeHTTPReqStr(host, str(port), api_call, body3, False)

        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(5)
        try:
            sock.connect(addr)
        except Exception as e:
            print(f"unable to connect to {host}:{port}")
            print(e)
            Utils.errorExit("Failed to connect to nodeop.")

        enc = "utf-8"
        sock.settimeout(3)
        maxMsgSize = 1024*1024
        resp1_data, resp2_data, resp3_data = None, None, None
        try:
            # send first request
            Utils.Print('sending request 1')
            sock.send(bytes(req1, enc))
            resp1_data = Utils.readHttpResponse(sock, maxMsgSize, enc)
            Utils.Print('resp1_data= \n', resp1_data)

            # send second request
            Utils.Print('sending request 2')
            sock.send(bytes(req2, enc))
            resp2_data = Utils.readHttpResponse(sock, maxMsgSize, enc)
            Utils.Print('resp2_data= \n', resp2_data)

            # send third request
            Utils.Print('sending request 3')
            sock.send(bytes(req3, enc))
            resp3_data = Utils.readHttpResponse(sock, maxMsgSize, enc)
            Utils.Print('resp3_data= \n', resp3_data)


            # request 3 has "Connection: close" in header, so the server must close the connection after response 3
            Utils.Print('waiting for the server to close the connection')
            try:
                d = sock.recv(1)
            except ConnectionResetError:
                d = b""
            except socket.timeout:
                Utils.errorExit('Socket still open after "Connection: close" in header: no end of stream')
            if len(d) > 0:
                Utils.errorExit(f'Socket still open after "Connection: close" in header: received {d!r}')

            Utils.Print("Socket connection closed as expected")

        except Exception as e:
            Utils.Print(e)
            Utils.errorExit("Failed to send/receive on socket")

        # extract response body
        resp1_json, resp2_json, resp3_json = None, None, None
        try:
            (hdr, resp1_json) = re.split('\r\n\r\n', resp1_data)
            (hdr, resp2_json) = re.split('\r\n\r\n', resp2_data)
            (hdr, resp3_json) = re.split('\r\n\r\n', resp3_data)
        except Exception as e:
            Utils.Print(e)
            Utils.errorExit("Improper HTTP response(s)")

        resp1, resp2, resp3 = None, None, None
        try:
            resp1 = json.loads(resp1_json)
            resp2 = json.loads(resp2_json)
            resp3 = json.loads(resp3_json)
        except Exception as e:
            Utils.Print(e)
            Utils.errorExit("Could not parse JSON response")

        self.assertIn('block_num', resp1)
        self.assertIn('block_num', resp2)
        self.assertIn('block_num', resp3)
        self.assertEqual(resp1['block_num'], 1)
        self.assertEqual(resp2['block_num'], 2)
        self.assertEqual(resp3['block_num'], 3)

    @classmethod
    def setUpClass(self):
        # Port-bearing attributes are set here, not in the class body: --help takes no lease.
        self.base_wallet_cmd_str = f"http://{TestHelper.LOCAL_HOST}:{TestHelper.DEFAULT_WALLET_PORT}"
        self.kiod = WalletMgr(True, TestHelper.DEFAULT_PORT, TestHelper.LOCAL_HOST, TestHelper.DEFAULT_WALLET_PORT,
                              TestHelper.LOCAL_HOST)
        self.p2p_peer_endpoint = f"localhost:{Utils.getPort(Utils.PortPluginHttpLocal)}"
        self.cleanEnv(self)
        self.startEnv(self)

    @classmethod
    def tearDownClass(self):
        self.killNodes(self)


if __name__ == "__main__":
    test_category = True if os.environ.get("PLUGIN_HTTP_TEST_CATEGORY") == "ON" else False

    parser = argparse.ArgumentParser()
    parser.add_argument('--keep-logs', action='store_true')
    parser.add_argument('unittest_args', nargs=argparse.REMAINDER)

    args = parser.parse_args()
    category_config = HttpCategoryConfig(test_category)
    keepLogs = args.keep_logs

    # Now set the sys.argv to the unittest_args (leaving sys.argv[0] alone)
    sys.argv[1:] = args.unittest_args
    suite = unittest.TestLoader().loadTestsFromTestCase(PluginHttpTest)
    results = unittest.TextTestRunner().run(suite)
    testSuccessful = True
    if not results.wasSuccessful():
        keepLogs = True
        testSuccessful = False
    if not keepLogs:
        PluginHttpTest().cleanEnv()

    exitCode = 0 if testSuccessful else 1
    exit(exitCode)
