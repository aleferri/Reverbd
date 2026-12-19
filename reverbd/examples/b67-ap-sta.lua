-- Two BCM4366c0 on b43-next's b67, each a FASTGate's chip as a PCIe card in
-- pmap's x86 guest: one an AP (hostapd), the other its station (iw
-- connect), on channel 36 at 20 MHz. The station joins and pings the AP,
-- the AP pings it back.

air { seed = 1, lookahead_us = 1 }

local ap = node "ap" {
    board = "askey-rtv1907-pcie", chanspec = "36/20", pos = {0, 0, 0}, txpower = 15,
    boot = {"PEER=10.0.0.2", "WAIT=10"},
}
local sta = node "sta" {
    board = "askey-rtv1907-pcie", chanspec = "36/20", pos = {5, 0, 0}, txpower = 15,
    boot = {"ROLE=sta", "UPWAIT=10", "PINGS=10", "WAIT=10"},
}

expect { from = ap, to = sta, kind = "mgmt", min = 3 }      -- beacons, auth, assoc
expect { from = sta, to = ap, kind = "mgmt", min = 2 }      -- auth, assoc
expect { from = sta, to = ap, kind = "data", min = 10 }
expect { from = ap, to = sta, kind = "data", min = 10 }
expect { from = ap, to = sta, kind = "ctl", min = 10 }      -- their ACKs
expect { finding = "malformed", max = 0 }
expect { finding = "response", max = 0 }
expect { finding = "causality", max = 0 }
expect { finding = "airtime", max = 0 }

run { until_s = 45 }
