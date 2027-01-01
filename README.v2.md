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

### Repair lost packets with FEC

Only in UDP transport. With `-F auto` or `-F on`, parity packets (Reed-Solomon code) are sent after each block of up to 10 packets. The other side can rebuild lost packets from them without a retransmission.

* `-F off`: the default. Don't send parity packets.
* `-F auto`: start when the average packet loss is 5% or more and the last two samples are, too. Stop when the average is below 2%. If the loss rises clearly after starting, FEC is stopped for 5 minutes, since the parity packets are probably overloading the link.
* `-F on`: always.

Each side sets the option for the packets it sends. To protect downloads, set it on the server. Parity packets are only sent to a peer which announces in its keepalive packets that it is able to use them, so versions without FEC still work.

It costs 30% to 60% more traffic, or more if there are only a few packets per second. It repairs random loss. It doesn't help if the packets are lost in long bursts, or because the link is overloaded.

The log shows when FEC is switched on or off, and how many packets were rebuilt or still lost. (Packets which only arrived after their parity are counted as rebuilt, too.)

Run `make -C tests` to test it.


## Install server

Except for the binary itself, to be compatible with ubuntu version 26.10 and later, which removed init.d and rc.local supports, put the file `systemd/minivtun2.service` into /etc/systemd/system directory, and put `systemd/minivtun2.conf` into `/etc` directory with appropriate values set.

Don't forget the iptables stuff. Use `iptables -t nat -A POSTROUTING -j SNAT -s 10.0.0.0/24 --to-source x.y.z.x` to setup the NAT for the incoming tunnel packets. In the meanwhile, `iptables-persistent` package can help to load the rule at startup.
