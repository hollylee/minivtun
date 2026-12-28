# README v2

## What's new in v2

### Support TCP transport

The server listens on tcp and udp simulteanously, in the same port specified in command line option. It accepts incoming data through either udp or tcp. Note one client can use one kind of transport only.

The client specifies the transport type in command line. if '-T' is specified, the tcp transport is used. Otherwise the udp transport is used as before.

### Using random IVs in each packet 

Using random IVs in each packet creates different output for same contents. But it needs to embedded the IV into net_msg. 
Therefore the net_msg structures are enlarged.

### Remove old crypto support

Removed 'des', 'desx', and 'rc4'.

### Include packet loss rate 

Only in UDP transport. The packet loss rate is included in keepalive packets.


## Install server

Except for the binary itself, to be compatible with ubuntu version 26.10 and later, which removed init.d and rc.local supports, put the file `systemd/minivtun2.service` into /etc/systemd/system directory, and put `systemd/minivtun2.conf` into `/etc` directory with appropriate values set.

Don't forget the iptables stuff. Use `iptables -t nat -A POSTROUTING -j SNAT -s 10.0.0.0/24 --to-source x.y.z.x` to setup the NAT for the incoming tunnel packets. In the meanwhile, `iptables-persistent` package can help to load the rule at startup.
