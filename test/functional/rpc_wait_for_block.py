#!/usr/bin/env python3
"""waitfornewblock and waitforblockheight: they return when the chain gets there or the time is up, and hold up nobody else."""
import threading
import time

from test_framework import CorgiTestFramework, assert_equal, assert_raises_rpc_error


class WaitForBlockTest(CorgiTestFramework):
    num_nodes = 1

    def run_test(self):
        node = self.nodes[0]
        node.generate(2)
        tip = {"hash": node.getbestblockhash(), "height": 2}

        self.log("with nothing happening they return at the timeout; a height already reached returns at once")
        started = time.time()
        assert_equal(node.waitfornewblock(1500), tip)
        assert time.time() - started >= 1.4
        assert_equal(node.waitforblockheight(2), tip)
        assert_equal(node.waitforblockheight(1, 0), tip)
        assert_equal(node.waitforblockheight(5, 500), tip)
        assert_raises_rpc_error(-8, None, node.waitfornewblock, -1)

        self.log("a block ends the wait, and other calls are answered meanwhile")
        for method, args, blocks in (("waitfornewblock", (30000,), 1), ("waitforblockheight", (6, 30000), 3)):
            result = {}
            waiter = threading.Thread(target=lambda: result.update(node.call(method, *args)))
            waiter.start()
            time.sleep(0.5)
            assert waiter.is_alive()
            node.generate(blocks)
            waiter.join(timeout=20)
            assert not waiter.is_alive(), method
            assert result["height"] >= (3 if method == "waitfornewblock" else 6), result
        assert_equal(result, {"hash": node.getbestblockhash(), "height": 6})


if __name__ == "__main__":
    WaitForBlockTest().main()
