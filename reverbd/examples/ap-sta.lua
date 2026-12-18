-- The Compaq CQ57's 4313 as an AP on the D6220's wl, the HP 550's 4312 as a
-- station on the E1200's wl, on channel 6: they associate and the station
-- sends data, while a BSS on channel 3 overlaps them and the link loses a
-- frame in a hundred. Halfway through the station walks away.

air { seed = 1, lookahead_us = 1 }

local ap = node "ap" {
    board = "compaq-cq57", chanspec = "6/20", pos = {0, 0, 0}, txpower = 18,
}
local sta = node "sta" {
    board = "hp-550", chanspec = "6/20", pos = {6, 0, 0}, txpower = 15,
    boot = {"insmod /lib/modules/wl_sta.o", "wl mpc 0", "wl up", "wl join b43test",
            "sleep 3", "ifconfig eth0 10.0.0.2 netmask 255.255.255.0 up",
            "wltx eth0 10.0.0.1 200 1472"},
}
beacons "neigh" {
    chanspec = "3/20", pos = {10, 5, 0}, txpower = 20,
    ssid = "neighbour", bssid = "02:00:00:00:99:01",
}

link(ap, sta, { loss = 0.01, mode = "fcs" })

at(10, function() sta:sh("wl assoc") end)     -- needs the agent in the E1200's image
at(20, function()
    log("sta walks to 40 m")
    sta:move{40, 0, 0}
end)
every(5, function() log("tick") end)

expect { from = ap, to = sta, kind = "mgmt", min = 3 }      -- beacons, auth, assoc
expect { from = sta, to = ap, kind = "data", min = 50 }
expect { from = ap, to = sta, kind = "ctl", min = 50 }      -- their ACKs
expect { finding = "malformed", max = 0 }
expect { finding = "response", max = 0 }
expect { finding = "causality", max = 0 }
expect { node = sta, commands = "ok" }
expect { node = sta, output = "^BSSID", min = 1 }

run { until_s = 40 }
