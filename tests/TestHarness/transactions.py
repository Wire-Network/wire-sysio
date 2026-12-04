#!/usr/bin/env python3

import json
import subprocess
import time

from .core_symbol import CORE_SYMBOL
from .depresolver import dep
from .queries import NodeopQueries
from .accounts import Account
from .testUtils import Utils

class Transactions(NodeopQueries):
    retry_num_blocks_default = 1
    # Default clio action-push subprocess timeout, in seconds, used to bound a stuck push.
    push_message_timeout_default = 45
    # Default number of clio action-push attempts for transient subjective CPU overages.
    push_message_cpu_retry_attempts_default = 5
    # Name prefix of the sysio accounts, which keep unlimited NET and CPU under sysio.roa.
    sysio_account_prefix = "sysio"

    def __init__(self, host, port, walletMgr=None):
        super().__init__(host, port, walletMgr)

    # Create & initialize account and return creation transactions. Return transaction json object
    def createInitializeAccount(self, account, creatorAccount, stakedDeposit=1000, waitForTransBlock=False, silentErrors=False, nodeOwner=None, stakeNet=100, stakeCPU=100, buyRAM=10000, exitOnError=False, sign=False, additionalArgs='', retry_num_blocks=None):
        signStr = NodeopQueries.sign_str(sign, [ creatorAccount.activePublicKey ])
        cmdDesc="create account"
        retry_num_blocks = self.retry_num_blocks_default if retry_num_blocks is None else retry_num_blocks
        retryStr = f"--retry-num-blocks {retry_num_blocks}" if waitForTransBlock else ""
        cmd=(f'{cmdDesc} -j {signStr} {creatorAccount.name} {account.name} \'{account.ownerPublicKey}\' '
             f'\'{account.activePublicKey}\' {additionalArgs} {retryStr}')
        msg="(creator account=%s, account=%s)" % (creatorAccount.name, account.name);
        trans=self.processClioCmd(cmd, cmdDesc, silentErrors=silentErrors, exitOnError=exitOnError, exitMsg=msg)
        self.trackCmdTransaction(trans)
        transId=NodeopQueries.getTransId(trans)

        if stakedDeposit > 0:
            if not waitForTransBlock: # Wait for account creation to be finalized if we haven't already
                self.waitForTransactionInBlock(transId)
            trans = self.transferFunds(creatorAccount, account, NodeopQueries.currencyIntToStr(stakedDeposit, CORE_SYMBOL), "init", waitForTransBlock=waitForTransBlock)
            transId=NodeopQueries.getTransId(trans)

        if nodeOwner is not None and (stakeNet > 0 or stakeCPU > 0 or buyRAM > 0):
            if not waitForTransBlock:
                self.waitForTransactionInBlock(transId)
            trans = self.addRoaPolicy(nodeOwner, account, net=stakeNet, cpu=stakeCPU, ram=buyRAM, waitForTransBlock=waitForTransBlock)
            transId=NodeopQueries.getTransId(trans)

        return trans

    def createAccount(self, account, creatorAccount, stakedDeposit=1000, waitForTransBlock=False, silentErrors=False,exitOnError=False, sign=False, retry_num_blocks=None):
        """Create account and return creation transactions. Return transaction json object.
        waitForTransBlock: wait on creation transaction id to appear in a block."""
        signStr = NodeopQueries.sign_str(sign, [ creatorAccount.activePublicKey ])
        cmdDesc="create account"
        retry_num_blocks = self.retry_num_blocks_default if retry_num_blocks is None else retry_num_blocks
        retryStr = f"--retry-num-blocks {retry_num_blocks}" if waitForTransBlock else ""
        cmd=(f"{cmdDesc} -j {signStr} {creatorAccount.name} {account.name} {account.ownerPublicKey} "
             f"{account.activePublicKey} {retryStr}")
        msg="(creator account=%s, account=%s)" % (creatorAccount.name, account.name);
        trans=self.processClioCmd(cmd, cmdDesc, silentErrors=silentErrors, exitOnError=exitOnError, exitMsg=msg)
        self.trackCmdTransaction(trans)
        transId=NodeopQueries.getTransId(trans)

        if stakedDeposit > 0:
            if not waitForTransBlock: # account creation needs to be finalized before transfer can happen so wait if we haven't already
                self.waitForTransactionInBlock(transId)
            trans = self.transferFunds(creatorAccount, account, "%0.04f %s" % (stakedDeposit/10000, CORE_SYMBOL), "init")
            self.trackCmdTransaction(trans)
            transId=NodeopQueries.getTransId(trans)

        return trans

    def transferFundsCmdArr(self, source, destination, amountStr, memo, retry, sign, dontSend, expiration, skipSign):
        assert isinstance(amountStr, str)
        assert(source)
        assert(isinstance(source, Account))
        assert(destination)
        assert(isinstance(destination, Account))
        assert(expiration is None or isinstance(expiration, int))

        dontSendStr = ""
        if dontSend:
            dontSendStr = "--dont-broadcast "
            if expiration is None:
                # default transaction expiration to be 4 minutes in the future
                expiration = 240

        expirationStr = ""
        if expiration is not None:
            expirationStr = "--expiration %d " % (expiration)

        cmd="%s %s -v transfer %s -j %s %s" % (
            Utils.SysClientPath, self.sysClientArgs(), self.getRetryCmdArg(retry), dontSendStr, expirationStr)
        cmdArr=cmd.split()
        # not using sign_str, since cmdArr messes up the string
        if sign:
            cmdArr.append("--sign-with")
            cmdArr.append("[ \"%s\" ]" % (source.activePublicKey))

        if skipSign:
            cmdArr.append("--skip-sign")

        cmdArr.append(source.name)
        cmdArr.append(destination.name)
        cmdArr.append(amountStr)
        cmdArr.append(memo)
        s=" ".join(cmdArr)
        if Utils.Debug: Utils.Print("cmd: %s" % (s))
        return cmdArr

    # Trasfer funds. Returns "transfer" json return object
    def transferFunds(self, source, destination, amountStr, memo="memo", waitForTransBlock=False, exitOnError=True, reportStatus=True, retry=None, sign=False, dontSend=False, expiration=90, skipSign=False):
        cmdArr = self.transferFundsCmdArr(source, destination, amountStr, memo, retry, sign, dontSend, expiration, skipSign)
        if waitForTransBlock:
            cmdArr.append('--retry-num-blocks')
            cmdArr.append('1')
        trans=None
        start=time.perf_counter()
        try:
            trans=Utils.runCmdArrReturnJson(cmdArr)
            if Utils.Debug:
                end=time.perf_counter()
                Utils.Print("cmd Duration: %.3f sec" % (end-start))
            if not dontSend:
                self.trackCmdTransaction(trans, reportStatus=reportStatus)
        except subprocess.CalledProcessError as ex:
            end=time.perf_counter()
            msg=Utils.decodeProcessOutput(ex.stderr)
            Utils.Print("ERROR: Exception during funds transfer.  cmd Duration: %.3f sec.  %s" % (end-start, msg))
            if exitOnError:
                Utils.cmdError("could not transfer \"%s\" from %s to %s" % (amountStr, source, destination))
                Utils.errorExit("Failed to transfer \"%s\" from %s to %s" % (amountStr, source, destination))
            return None

        if trans is None:
            Utils.cmdError("could not transfer \"%s\" from %s to %s" % (amountStr, source, destination))
            Utils.errorExit("Failed to transfer \"%s\" from %s to %s" % (amountStr, source, destination))

        return trans

    # Trasfer funds. Returns (popen, cmdArr) for checkDelayedOutput
    def transferFundsAsync(self, source, destination, amountStr, memo="memo", exitOnError=True, retry=None, sign=False, dontSend=False, expiration=90, skipSign=False):
        cmdArr = self.transferFundsCmdArr(source, destination, amountStr, memo, retry, sign, dontSend, expiration, skipSign)
        start=time.perf_counter()
        try:
            popen=Utils.delayedCheckOutput(cmdArr)
            if Utils.Debug:
                end=time.perf_counter()
                Utils.Print("cmd Duration: %.3f sec" % (end-start))
        except subprocess.CalledProcessError as ex:
            end=time.perf_counter()
            msg=ex.stderr.decode("utf-8")
            Utils.Print("ERROR: Exception during spawn of funds transfer.  cmd Duration: %.3f sec.  %s" % (end-start, msg))
            if exitOnError:
                Utils.cmdError("could not transfer \"%s\" from %s to %s" % (amountStr, source, destination))
                Utils.errorExit("Failed to transfer \"%s\" from %s to %s" % (amountStr, source, destination))
            return None, None

        return popen, cmdArr

    # publish contract and return transaction as json object
    def publishContract(self, account, contractDir, wasmFile, abiFile, waitForTransBlock=True, shouldFail=False, sign=False, retryNum:int=5):
        assert(isinstance(retryNum, int))
        signStr = NodeopQueries.sign_str(sign, [ account.activePublicKey ])
        cmd=f"{Utils.SysClientPath} {self.sysClientArgs()} -v set contract -j {signStr} {account.name} {contractDir}"
        cmd += "" if wasmFile is None else (" "+ wasmFile)
        cmd += "" if abiFile is None else (" " + abiFile)
        if Utils.Debug: Utils.Print("cmd: %s" % (cmd))
        retries = 0
        trans=None
        while retries < retryNum:
            trans=None
            if Utils.Debug and retries > 0:
                Utils.Print(f"Retrying: {cmd}")
            retries = retries + 1
            start=time.perf_counter()
            try:
                trans=Utils.runCmdReturnJson(cmd, trace=False, silentErrors=shouldFail)
                self.trackCmdTransaction(trans)
                if Utils.Debug:
                    end=time.perf_counter()
                    Utils.Print("cmd Duration: %.3f sec" % (end-start))
            except subprocess.CalledProcessError as ex:
                if not shouldFail:
                    end=time.perf_counter()
                    out=ex.output.decode("utf-8")
                    msg=ex.stderr.decode("utf-8")
                    Utils.Print("ERROR: Exception during set contract. stderr: %s.  stdout: %s.  cmd Duration: %.3f sec." % (msg, out, end-start))
                    continue
                else:
                    retMap={}
                    retMap["returncode"]=ex.returncode
                    retMap["cmd"]=ex.cmd
                    retMap["output"]=ex.output
                    retMap["stderr"]=ex.stderr
                    return retMap

            if shouldFail:
                if trans["processed"]["except"] != None:
                    retMap={}
                    retMap["returncode"]=0
                    retMap["cmd"]=cmd
                    retMap["output"]=bytes(str(trans),'utf-8')
                    return retMap
                else:
                    Utils.Print("ERROR: The publish contract did not fail as expected.")
                    return None

            NodeopQueries.validateTransaction(trans)
            if not waitForTransBlock:
                return trans
            transId=NodeopQueries.getTransId(trans)
            if self.waitForTransactionInBlock(transId, timeout=30, exitOnError=False):
                break

        return trans

    # set code or abi and return True for success and False for failure
    def setCodeOrAbi(self, account, setType, setFile, returnTrans=False):
        cmd=f"{Utils.SysClientPath} {self.sysClientArgs()} -v set {setType} -j {account.name} {setFile} "
        if Utils.Debug: Utils.Print("cmd: %s" % (cmd))
        try:
            trans=Utils.runCmdReturnJson(cmd, trace=False)
            self.trackCmdTransaction(trans)
        except subprocess.CalledProcessError as ex:
            msg=ex.stderr.decode("utf-8")
            Utils.Print("ERROR: Exception during set %s. stderr: %s." % (setType, msg))
            return False if not returnTrans else None

        return True if not returnTrans else trans

    # returns tuple with indication if transaction was successfully sent and either the transaction or else the exception output
    def pushTransaction(self, trans, opts="", silentErrors=False, permissions=None):
        assert(isinstance(trans, dict))
        if isinstance(permissions, str):
            permissions=[permissions]

        cmd="%s %s push transaction -j" % (Utils.SysClientPath, self.sysClientArgs())
        cmdArr=cmd.split()
        transStr = json.dumps(trans, separators=(',', ':'))
        transStr = transStr.replace("'", '"')
        cmdArr.append(transStr)
        if opts is not None:
            cmdArr += opts.split()
        if permissions is not None:
            for permission in permissions:
                cmdArr.append("-p")
                cmdArr.append(permission)

        s=" ".join(cmdArr)
        if Utils.Debug: Utils.Print("cmd: %s" % (cmdArr))
        start=time.perf_counter()
        try:
            retTrans=Utils.runCmdArrReturnJson(cmdArr)
            self.trackCmdTransaction(retTrans, ignoreNonTrans=True)
            if Utils.Debug:
                end=time.perf_counter()
                Utils.Print("cmd Duration: %.3f sec" % (end-start))
            return (NodeopQueries.getTransStatus(retTrans) == 'executed', retTrans)
        except subprocess.CalledProcessError as ex:
            msg=ex.stderr.decode("utf-8")
            if not silentErrors:
                end=time.perf_counter()
                Utils.Print("ERROR: Exception during push transaction.  cmd Duration=%.3f sec.  %s" % (end - start, msg))
            return (False, msg)

    # returns tuple with transaction execution status and transaction
    def pushMessage(self, account, action, data, opts, silentErrors=False, signatures=None, expectTrxTrace=True,
                    timeout=None, cpuRetryAttempts=None):
        """Push an action with clio, retrying transient subjective CPU failures."""
        if timeout is None:
            timeout = self.push_message_timeout_default
        if cpuRetryAttempts is None:
            cpuRetryAttempts = self.push_message_cpu_retry_attempts_default
        assert(isinstance(cpuRetryAttempts, int) and cpuRetryAttempts > 0)
        cmd="%s %s push action -j %s %s" % (Utils.SysClientPath, self.sysClientArgs(), account, action)
        cmdArr=cmd.split()
        # not using sign_str, since cmdArr messes up the string
        if signatures is not None:
            cmdArr.append("--sign-with")
            cmdArr.append("[ \"%s\" ]" % ("\", \"".join(signatures)))
        if data is not None:
            cmdArr.append(data)
        if opts is not None:
            cmdArr += opts.split()
        if Utils.Debug: Utils.Print("cmd: %s" % (cmdArr))
        retries = cpuRetryAttempts
        start=time.perf_counter()
        while retries > 0:
            retries -= 1
            try:
                trans=Utils.runCmdArrReturnJson(cmdArr, timeout=timeout)
                self.trackCmdTransaction(trans, ignoreNonTrans=True)
                if Utils.Debug:
                    end=time.perf_counter()
                    Utils.Print("cmd Duration: %.3f sec" % (end-start))
                return (NodeopQueries.getTransStatus(trans) == 'executed' if expectTrxTrace else True, trans)
            except subprocess.CalledProcessError as ex:
                msg=Utils.decodeProcessOutput(ex.stderr)
                output=Utils.decodeProcessOutput(ex.output)
                if not silentErrors:
                    end=time.perf_counter()
                    Utils.Print("ERROR: Exception during push message. retry %s. stderr: %s. stdout: %s.  cmd Duration=%.3f sec." % (retries, msg, output, end - start))
                if retries > 0 and "tx_cpu_usage_exceeded" in output:
                    Utils.Print(f"Retrying {cmd} due to: tx_cpu_usage_exceeded")
                    continue # try again
                # JSON-mode clio writes an executed transaction's contract exception to stdout
                # and may leave stderr empty. Preserve that diagnostic for callers asserting the
                # expected rejection while retaining stderr as the preferred error channel.
                return (False, msg or output)
            except subprocess.TimeoutExpired as ex:
                msg=str(ex)
                output=Utils.decodeProcessOutput(ex.output)
                error=Utils.decodeProcessOutput(ex.stderr)
                if not silentErrors:
                    end=time.perf_counter()
                    Utils.Print(
                        "ERROR: Timeout during push message. retry %s. cmd timeout=%s. stderr: %s. stdout: %s. cmd Duration=%.3f sec." %
                        (retries, ex.timeout, error, output, end - start))
                # The killed clio process may have already broadcast the transaction before timing out; do not retry.
                return (False, msg)

    def setPermission(self, account, code, pType, requirement, waitForTransBlock=False, exitOnError=False, sign=False):
        assert(isinstance(account, Account))
        assert(isinstance(code, Account))
        signStr = NodeopQueries.sign_str(sign, [ account.activePublicKey ])
        cmdDesc="set action permission"
        cmd="%s -j %s %s %s %s %s" % (cmdDesc, signStr, account.name, code.name, pType, requirement)
        trans=self.processClioCmd(cmd, cmdDesc, silentErrors=False, exitOnError=exitOnError)
        self.trackCmdTransaction(trans)

        return self.waitForTransBlockIfNeeded(trans, waitForTransBlock, exitOnError=exitOnError)

    def setPriv(self, account, grantingAccount, isPriv=True, waitForTransBlock=False, exitOnError=False, sign=False):
        assert(isinstance(account, Account))
        assert(isinstance(grantingAccount, Account))
        signStr = NodeopQueries.sign_str(sign, [ grantingAccount.activePublicKey ])
        cmdDesc="push action"
        argsStr = "{" + f'"account":"{account.name}", "is_priv":{1 if isPriv else 0}' + "}"
        cmd=f"{cmdDesc} -j {signStr} sysio setpriv '{argsStr}' -p {grantingAccount.name}@active"
        trans=self.processClioCmd(cmd, cmdDesc, silentErrors=False, exitOnError=exitOnError)
        self.trackCmdTransaction(trans)

        return self.waitForTransBlockIfNeeded(trans, waitForTransBlock, exitOnError=exitOnError)

    def addRoaPolicy(self, issuer, owner, net=0, cpu=0, ram=0, waitForTransBlock=False, exitOnError=False, sign=False):
        assert(isinstance(owner, Account))
        assert(isinstance(issuer, Account))
        signStr = NodeopQueries.sign_str(sign, [issuer.activePublicKey])
        cmdDesc="push action"
        time_block = self.getHeadBlockNum()
        # sysio.roa::addpolicy requires every weight in the core SYS symbol (4-precision); a bare
        # "{net} SYS" renders as a 0-precision asset and is rejected ("policy weights must be
        # denominated in the core SYS symbol"). net/cpu/ram are smallest-unit integers, so format them
        # with currencyIntToStr exactly like every other currency value in the harness -- this yields
        # the correct 4-precision symbol while preserving the raw amounts (e.g. 10000 -> "1.0000 SYS").
        netStr = NodeopQueries.currencyIntToStr(net, CORE_SYMBOL)
        cpuStr = NodeopQueries.currencyIntToStr(cpu, CORE_SYMBOL)
        ramStr = NodeopQueries.currencyIntToStr(ram, CORE_SYMBOL)
        args = {"issuer": issuer.name, "owner": owner.name, "net_weight": netStr, "cpu_weight": cpuStr,
                "ram_weight": ramStr, "time_block": time_block, "network_gen": 0}

        setLimits = self.finiteLimitsAction(owner)
        if setLimits is not None:
            # In the grant's transaction: an unlimited RAM limit set to 0 on its own fails the RAM check.
            addPolicy = {"account": "sysio.roa", "name": "addpolicy",
                         "authorization": [{"actor": issuer.name, "permission": "active"}], "data": args}
            trx = {"actions": [setLimits, addPolicy]}
            opts = ""
            if sign:
                # Of the issuer's key and sysio@active's keys (for setalimits), only those the chain requires.
                available = [issuer.activePublicKey] + self.permissionKeys("sysio", "active")
                opts = "--sign-with " + json.dumps(self.requiredKeys(trx, available), separators=(",", ":"))
            executed, trans = self.pushTransaction(trx, opts=opts)
            if not executed:
                if exitOnError:
                    Utils.errorExit(f"addpolicy for {owner.name} failed: {trans}")
                return None
            return self.waitForTransBlockIfNeeded(trans, waitForTransBlock, exitOnError=exitOnError)

        argsStr = json.dumps(args)
        cmd = (f"{cmdDesc} -j {signStr} sysio.roa addpolicy  '{argsStr}' -p {issuer.name}@active")
        trans=self.processClioCmd(cmd, cmdDesc, silentErrors=False, exitOnError=exitOnError)
        self.trackCmdTransaction(trans)

        return self.waitForTransBlockIfNeeded(trans, waitForTransBlock, exitOnError=exitOnError)

    def requiredKeys(self, trx, availableKeys):
        """Return the subset of ``availableKeys`` the chain requires to sign ``trx`` (``get_required_keys``)."""
        payload = {"transaction": trx, "available_keys": list(dict.fromkeys(availableKeys))}
        result = self.processUrllibRequest("chain", "get_required_keys", payload, exitOnError=True)
        return result["payload"]["required_keys"]

    def permissionKeys(self, accountName, permission):
        """Return the public keys of ``accountName@permission`` as the chain reports them."""
        account = self.getSysioAccount(accountName, exitOnError=True)
        for perm in account["permissions"]:
            if perm["perm_name"] == permission:
                return [keyWeight["key"] for keyWeight in perm["required_auth"]["keys"]]
        Utils.errorExit(f"{accountName} has no {permission} permission")

    def finiteLimitsAction(self, owner):
        """Return sysio's ``setalimits`` action giving ``owner`` finite limits, or None when every limit is finite or
        the account cannot be read.

        Each unlimited (-1) limit becomes 0, and sysio accounts keep unlimited NET and CPU. Accounts created while
        ``sysio`` runs sysio.bios start unlimited, and sysio.roa refuses a policy for an owner with an unlimited
        limit; in production sysio.system's newaccount makes every account finite.
        """
        account = self.getSysioAccount(owner.name)
        if account is None:
            return None
        ram, net, cpu = int(account["ram_quota"]), int(account["net_weight"]), int(account["cpu_weight"])
        # The chain's name prefix: everything before the last dot, without the dots that end it.
        sysioAccount = owner.name.rsplit(".", 1)[0].rstrip(".") == Transactions.sysio_account_prefix
        if ram >= 0 and (sysioAccount or (net >= 0 and cpu >= 0)):
            return None
        return {"account": "sysio", "name": "setalimits",
                "authorization": [{"actor": "sysio", "permission": "active"}],
                "data": {"account": owner.name, "ram_bytes": max(ram, 0),
                         "net_weight": net if sysioAccount else max(net, 0),
                         "cpu_weight": cpu if sysioAccount else max(cpu, 0)}}

    def regproducer(self, producer, url, location, waitForTransBlock=False, silentErrors=True, exitOnError=False, sign=False, retry_num_blocks=None):
        signStr = NodeopQueries.sign_str(sign, [ producer.activePublicKey ])
        cmdDesc = "system regproducer"
        retry_num_blocks = self.retry_num_blocks_default if retry_num_blocks is None else retry_num_blocks
        retryStr = f"--retry-num-blocks {retry_num_blocks}" if waitForTransBlock else ""
        cmd = f'{cmdDesc} -j {signStr} {producer.name} {producer.activePublicKey} {url} {location} {retryStr}'
        msg = f"producer={producer.name}"
        trans = self.processClioCmd(cmd, cmdDesc, silentErrors=silentErrors, exitOnError=exitOnError, exitMsg=msg)
        self.trackCmdTransaction(trans)

        return trans

    def unregprod(self, producer, waitForTransBlock=False, silentErrors=True, exitOnError=False, sign=False, retry_num_blocks=None):
        signStr = NodeopQueries.sign_str(sign, [ producer.activePublicKey ])
        cmdDesc = "system unregprod"
        retry_num_blocks = self.retry_num_blocks_default if retry_num_blocks is None else retry_num_blocks
        retryStr = f"--retry-num-blocks {retry_num_blocks}" if waitForTransBlock else ""
        cmd = f'{cmdDesc} -j {signStr} {producer.name} {retryStr}'
        msg = f"producer={producer.name}"
        trans = self.processClioCmd(cmd, cmdDesc, silentErrors=silentErrors, exitOnError=exitOnError, exitMsg=msg)
        self.trackCmdTransaction(trans)

        return trans

    # Require producer_api_plugin
    # Return an array of feature digests to be preactivated in a correct order respecting dependencies
    # but skip "PREACTIVATE_FEATURE"
    # Require producer_api_plugin
    def getAllBuiltinFeatureDigestsToActivate(self):
        protocolFeatures = {}
        supportedProtocolFeatures = self.getSupportedProtocolFeatures()
        if Utils.Debug: Utils.Print(f"getSupportedProtocolFeatures: {json.dumps(supportedProtocolFeatures, indent=4)}")
        for protocolFeature in supportedProtocolFeatures["payload"]:
            for spec in protocolFeature["specification"]:
                if (spec["name"] == "builtin_feature_codename"):
                    codename = spec["value"]
                    # Filter out "PREACTIVATE_FEATURE"
                    if codename != "PREACTIVATE_FEATURE":
                        protocolFeatures[protocolFeature["feature_digest"]] = protocolFeature["dependencies"]
                    break
        return dep(protocolFeatures)


    # Require PREACTIVATE_FEATURE to be activated and require sysio.bios with preactivate_feature
    def activateProtocolFeatures(self, featureDigests:list):
        for group in featureDigests:
            for digest in group:
                Utils.Print("push activate action with digest {}".format(digest))
                data="{{\"feature_digest\":{}}}".format(digest)
                opts="--permission sysio@active"
                success, trans=self.pushMessage("sysio", "activate", data, opts)
                if not success:
                    Utils.Print("ERROR: Failed to preactive digest {}".format(digest))
                    return None
            self.waitForTransactionInBlock(trans['transaction_id'])
            # protocol features are activated in the next start_block, wait one more block
            self.waitForHeadToAdvance()

    # Require PREACTIVATE_FEATURE to be activated and require sysio.bios with preactivate_feature
    def activateAllBuiltinProtocolFeature(self):
        sorted_groups_of_digests = self.getAllBuiltinFeatureDigestsToActivate()
        self.activateProtocolFeatures(sorted_groups_of_digests)
