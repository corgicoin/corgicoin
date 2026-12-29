#!/usr/bin/env python3
"""-rpcmaxconnections, -rpcservertimeout and -rpcmaxbody must be whole numbers of at least 1, or the node does not start.

A value that is not a number reads as 0 (GetArg is atoi64). -rpcmaxconnections=abc then made every RPC call, stop included,
answer 503: the node ran, could not be told anything, and only a signal stopped it. -rpcmaxbody=-1 or =abc made every
request too large, and -rpcservertimeout=abc switched the timeout off. They are refused at start now, with the option and
the value in the message. Good values start the node as before.
"""
from test_framework import AssertionFailed, CorgiTestFramework, assert_equal

BAD = ["-rpcmaxconnections=abc", "-rpcmaxconnections=0", "-rpcmaxconnections=-3", "-rpcmaxconnections=",
       "-rpcservertimeout=abc", "-rpcservertimeout=0", "-rpcservertimeout=1.5", "-rpcservertimeout=99999999999",
       "-rpcmaxbody=-1", "-rpcmaxbody=abc", "-rpcmaxbody=0", "-rpcmaxbody=12x"]


class BadNumericOptionsTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.stop()
        for opt in BAD:
            self.log("%s is refused at start" % opt)
            try:
                node.start([opt])
            except AssertionFailed as e:
                assert opt.split("=")[0] in str(e) or opt.split("=")[0] in open(node.stderr_log, errors="replace").read(), (opt, str(e))
                continue
            node.rpc.stop()
            raise AssertionError("%s was accepted" % opt)
        self.log("good values start the node and it answers")
        node.start(["-rpcmaxconnections=10", "-rpcservertimeout=5", "-rpcmaxbody=1000000"])
        assert_equal(node.getblockcount(), 0)


if __name__ == "__main__":
    BadNumericOptionsTest().main()
