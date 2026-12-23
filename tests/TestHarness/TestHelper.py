from .testUtils import Utils
from .Cluster import Cluster
from .WalletMgr import WalletMgr
from datetime import datetime
import platform

try:
    from datetime import UTC
except ImportError:
    from datetime import timezone
    UTC=timezone.utc

import argparse

class AppArgs:
    def __init__(self):
        self.args=[]

    class AppArg:
        def __init__(self, flag, help, type=None, default=None, choices=None, action=None):
            self.flag=flag
            self.type=type
            self.help=help
            self.default=default
            self.choices=choices
            self.action=action

    def add(self, flag, type, help, default=None, action=None, choices=None):
        arg=self.AppArg(flag, help, action=action, type=type, default=default, choices=choices)
        self.args.append(arg)

    def add_bool(self, flag, help, action='store_true'):
        arg=self.AppArg(flag, help, action=action)
        self.args.append(arg)


class _LeasedPort:
    """Class attribute that looks up a leased port on first access, not at import.

    Importing the harness, or running a test with --help, therefore takes no lease.
    """
    def __init__(self, category):
        self.category = category

    def __get__(self, instance, owner):
        return Utils.getPort(self.category)


# pylint: disable=too-many-instance-attributes
class TestHelper(object):
    LOCAL_HOST="localhost"
    DEFAULT_PORT=_LeasedPort(Utils.PortNodeHttp)
    DEFAULT_WALLET_PORT=_LeasedPort(Utils.PortWallet)

    @staticmethod
    # pylint: disable=too-many-branches
    # pylint: disable=too-many-statements
    def createArgumentParser(includeArgs, applicationSpecificArgs=AppArgs(), suppressHelp: bool=False) -> argparse.ArgumentParser:
        """Accepts set of arguments, builds argument parser and returns parse_args() output."""
        assert(includeArgs)
        assert(isinstance(includeArgs, set))
        assert(isinstance(applicationSpecificArgs, AppArgs))

        thParser = argparse.ArgumentParser(add_help=True, formatter_class=argparse.ArgumentDefaultsHelpFormatter)
        thGrpTitle = "Test Helper Arguments"
        thGrpDescription="Test Helper configuration items used to configure and spin up the regression test framework and blockchain environment."
        thGrp = thParser.add_argument_group(title=None if suppressHelp else thGrpTitle, description=None if suppressHelp else thGrpDescription)

        if "-p" in includeArgs:
            thGrp.add_argument("-p", type=int, help=argparse.SUPPRESS if suppressHelp else "producing nodes count", default=1)
        if "-n" in includeArgs:
            thGrp.add_argument("-n", type=int, help=argparse.SUPPRESS if suppressHelp else "total nodes", default=0)
        if "-d" in includeArgs:
            thGrp.add_argument("-d", type=int, help=argparse.SUPPRESS if suppressHelp else "delay between nodes startup", default=2)
        if "--nodes-file" in includeArgs:
            thGrp.add_argument("--nodes-file", type=str, help=argparse.SUPPRESS if suppressHelp else "File containing nodes info in JSON format.")
        if "-s" in includeArgs:
            thGrp.add_argument("-s", type=str, help=argparse.SUPPRESS if suppressHelp else "topology", choices=['star', 'mesh', 'ring', 'line'], default="mesh")
        if "-c" in includeArgs:
            thGrp.add_argument("-c", type=str, help=argparse.SUPPRESS if suppressHelp else "chain strategy",
                    choices=[Utils.SyncResyncTag, Utils.SyncReplayTag, Utils.SyncNoneTag, Utils.SyncHardReplayTag],
                    default=Utils.SyncResyncTag)
        if "--kill-sig" in includeArgs:
            thGrp.add_argument("--kill-sig", type=str, choices=[Utils.SigKillTag, Utils.SigTermTag], help=argparse.SUPPRESS if suppressHelp else "kill signal.",
                    default=Utils.SigKillTag)
        if "--kill-count" in includeArgs:
            thGrp.add_argument("--kill-count", type=int, help=argparse.SUPPRESS if suppressHelp else "nodeop instances to kill", default=-1)
        if "--terminate-at-block" in includeArgs:
            thGrp.add_argument("--terminate-at-block", type=int, help=argparse.SUPPRESS if suppressHelp else "block to terminate on when replaying", default=0)
        if "--seed" in includeArgs:
            thGrp.add_argument("--seed", type=int, help=argparse.SUPPRESS if suppressHelp else "random seed", default=1)

        if "--host" in includeArgs:
            thGrp.add_argument("--host", type=str, help=argparse.SUPPRESS if suppressHelp else "%s host name" % (Utils.SysServerName),
                                     default=TestHelper.LOCAL_HOST)
        if "--port" in includeArgs:
            thGrp.add_argument("--port", type=int, help=argparse.SUPPRESS if suppressHelp else "%s host port (default: this test's leased node HTTP port)" % Utils.SysServerName,
                                     default=None)
        if "--wallet-host" in includeArgs:
            thGrp.add_argument("--wallet-host", type=str, help=argparse.SUPPRESS if suppressHelp else "%s host" % Utils.SysWalletName,
                                     default=TestHelper.LOCAL_HOST)
        if "--wallet-port" in includeArgs:
            thGrp.add_argument("--wallet-port", type=int, help=argparse.SUPPRESS if suppressHelp else "%s port (default: this test's leased wallet port)" % Utils.SysWalletName,
                                     default=None)
        if "--prod-count" in includeArgs:
            thGrp.add_argument("-c", "--prod-count", type=int, help=argparse.SUPPRESS if suppressHelp else "Per node producer count", default=21)
        if "--defproducera_prvt_key" in includeArgs:
            thGrp.add_argument("--defproducera_prvt_key", type=str, help=argparse.SUPPRESS if suppressHelp else "defproducera private key.")
        if "--defproducerb_prvt_key" in includeArgs:
            thGrp.add_argument("--defproducerb_prvt_key", type=str, help=argparse.SUPPRESS if suppressHelp else "defproducerb private key.")
        if "--dump-error-details" in includeArgs:
            thGrp.add_argument("--dump-error-details",
                                     help=argparse.SUPPRESS if suppressHelp else "Upon error print etc/sysio/node_*/config.ini and <test_name><pid>/node_*/stderr.log to stdout",
                                     action='store_true')
        if "--dont-launch" in includeArgs:
            thGrp.add_argument("--dont-launch", help=argparse.SUPPRESS if suppressHelp else "Don't launch own node. Assume node is already running.",
                                     action='store_true')
        if "--activate-if" in includeArgs:
            thGrp.add_argument("--activate-if", help=argparse.SUPPRESS if suppressHelp else "Activate instant finality during bios boot.",
                                     action='store_true', default=True)
        if "--keep-logs" in includeArgs:
            thGrp.add_argument("--keep-logs", help=argparse.SUPPRESS if suppressHelp else "Don't delete <test_name><pid>/node_* folders, or other test specific log directories, upon test completion",
                                     action='store_true')
        if "-v" in includeArgs:
            thGrp.add_argument("-v", help=argparse.SUPPRESS if suppressHelp else "verbose logging", action='store_true')
        if "--leave-running" in includeArgs:
            thGrp.add_argument("--leave-running", help=argparse.SUPPRESS if suppressHelp else "Leave cluster running after test finishes", action='store_true')
        if "--only-bios" in includeArgs:
            thGrp.add_argument("--only-bios", help=argparse.SUPPRESS if suppressHelp else "Limit testing to bios node.", action='store_true')
        if "--sanity-test" in includeArgs:
            thGrp.add_argument("--sanity-test", help=argparse.SUPPRESS if suppressHelp else "Validates nodeop and kiod are in path and can be started up.", action='store_true')
        if "--alternate-version-labels-file" in includeArgs:
            thGrp.add_argument("--alternate-version-labels-file", type=str, help=argparse.SUPPRESS if suppressHelp else "Provide a file to define the labels that can be used in the test and the path to the version installation associated with that.")
        if "--error-log-path" in includeArgs:
            thGrp.add_argument("--error-log-path", type=str, help=argparse.SUPPRESS if suppressHelp else "Provide path to error file for use when remotely running a test from another test.")
        if "--unshared" in includeArgs:
            thGrp.add_argument("--unshared", help=argparse.SUPPRESS if suppressHelp else "Run test in isolated network namespace", action='store_true')

        if len(applicationSpecificArgs.args) > 0:
            appArgsGrpTitle="Application Specific Arguments"
            appArgsGrpdescription="Test Helper configuration items used to configure and spin up the regression test framework and blockchain environment."
            appArgsGrp = thParser.add_argument_group(title=None if suppressHelp else appArgsGrpTitle, description=None if suppressHelp else appArgsGrpdescription)
            for arg in applicationSpecificArgs.args:
                if arg.type is not None:
                    appArgsGrp.add_argument(arg.flag, action=arg.action, type=arg.type, help=argparse.SUPPRESS if suppressHelp else arg.help, choices=arg.choices, default=arg.default)
                else:
                    appArgsGrp.add_argument(arg.flag, help=argparse.SUPPRESS if suppressHelp else arg.help, action=arg.action)

        return thParser

    @staticmethod
    # pylint: disable=too-many-branches
    # pylint: disable=too-many-statements
    def parse_args(includeArgs, applicationSpecificArgs=AppArgs()):
        parser = TestHelper.createArgumentParser(includeArgs=includeArgs, applicationSpecificArgs=applicationSpecificArgs)
        args = parser.parse_args()
        # Port defaults are filled after parsing so --help takes no lease.
        if "--port" in includeArgs and args.port is None:
            args.port = TestHelper.DEFAULT_PORT
        if "--wallet-port" in includeArgs and args.wallet_port is None:
            args.wallet_port = TestHelper.DEFAULT_WALLET_PORT
        return args

    @staticmethod
    def printSystemInfo(prefix):
        """Print system information to stdout. Print prefix first."""
        if prefix:
            Utils.Print(str(prefix))
        clientVersion=Cluster.getClientVersion()
        Utils.Print("UTC time: %s" % str(datetime.now(UTC)))
        Utils.Print("SYS Client version: %s" % (clientVersion))
        Utils.Print("Processor: %s" % (platform.processor()))
        Utils.Print("OS name: %s" % (platform.platform()))
    
    @staticmethod
    def shutdown(cluster, walletMgr, testSuccessful=True, dumpErrorDetails=False):
        """Cluster and WalletMgr shutdown and cleanup.

        Fails a successful test if a node logged that a connection callback ran off its strand.
        """
        assert(cluster)
        assert(isinstance(cluster, Cluster))
        if walletMgr:
            assert(isinstance(walletMgr, WalletMgr))
        assert(isinstance(testSuccessful, bool))
        assert(isinstance(dumpErrorDetails, bool))

        Utils.ShuttingDown=True

        # net_plugin logs this and stops the node, which exits normally
        offStrandNodes = [node.nodeId for node in cluster.getAllNodes()
                          if testSuccessful and node.findInLog("wrong strand: ")]
        testSuccessful = testSuccessful and not offStrandNodes

        if testSuccessful:
            Utils.Print("Test succeeded.")
        else:
            Utils.Print("Test failed.")

        def reportProductionAnalysis(thresholdMs):
            Utils.Print(Utils.FileDivider)
            for node in cluster.getAllNodes():
                missedBlocks=node.analyzeProduction(thresholdMs=thresholdMs)
                if len(missedBlocks) > 0:
                    Utils.Print("NodeId: %s produced the following blocks late: %s" % (node.nodeId, missedBlocks))

        if not testSuccessful and dumpErrorDetails:
            cluster.reportStatus()
            Utils.Print(Utils.FileDivider)
            psOut = Cluster.pgrepSysServers(timeout=60)
            Utils.Print("pgrep output:\n%s" % (psOut))
            reportProductionAnalysis(thresholdMs=0)
            Utils.Print("== Errors see above ==")
        elif dumpErrorDetails:
            # for now report these to know how many blocks we are missing production windows for
            reportProductionAnalysis(thresholdMs=200)

        cluster.testFailed = not testSuccessful
        if walletMgr:
            walletMgr.testFailed = not testSuccessful

        cluster.shutdown()
        if walletMgr:
            walletMgr.shutdown()

        assert not offStrandNodes, f"nodes {offStrandNodes} logged a connection callback off its strand"
