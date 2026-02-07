Open Netanim in /natanim do "./build/netanim"
./ns3 run firstt > drops.log
./ns3 run "firstt --seed=123 --dcs=5 --isps=3 --clients=1" > drops.log
'

./ns3 run "network_sim --seed=1 --dcs=1 --isps=2 --clients=100 --usePrio=0" > drops.log
./ns3 run "network_sim --seed=1 --dcs=2 --isps=2 --clients=6 --usePrio=1" > drops.log

./ns3 run "network_sim --seed=1 --dcs=2 --isps=2 --clients=100 --usePrio=1 --pWeb=0.50 --pVoice=0.60 --pVideo=0.40" > drops.log

python3 analyze_drops.py drops.log client_tiers.csv
python3 analyze_timeline.py drops.log client_tiers.csv

You can choose what kind of link connects any two nodes:
Type What You Can Configure
(wired, simple) DataRate and Delay
CSMA / Ethernet (shared medium) DataRate, Delay, # devices shared channel (LAN switch)
Wi-Fi Transmission power, rate control algorithm, propagation loss, PHY standard (802.11a/b/g/n/ac)

Data center → regional ISP: high-capacity point-to-point fiber (10 Gbps, 10 ms).
Regional ISP → local ISPs: lower-capacity backbone or regional link.
Local ISP → clients: Wi-Fi or CSMA/Ethernet.

Network level Parameters

Feature Typical Controls
Routing Static routes, global routing, or dynamic routing (RIP, OSPF-like).
Addressing assign subnets (e.g., 10.1.1.0/24, 10.2.0.0/16) to each link.
Queueing / Buffering Queue sizes, queue discipline (DropTail, RED, CoDel).
Error Models Simulate packet loss (e.g., 1% loss rate).
Bandwidth & Delay Realistic latency and throughput for each hop.

Transport & Application-Layer Simulation

You can simulate:
• TCP
• UDP (simple datagrams)

    •	Applications:
    •	BulkSendApplication (file transfer style)
    •	OnOffApplication (bursty traffic)
    •	PacketSink (for measuring throughput)
    •	Http3App, TcpSocketFactory (custom application scripts)

Each application can specify:
• Start/stop times
• Packet size
• Data rate or interpacket interval
• Destination IP/port

Measurment & Analysis

.pcap files Wireshark / Full packet captures (headers, TCP/UDP details, timestamps)
.xml (NetAnim) NetAnim GUI / Node topology, packet flows, animations
.tr or .csv FlowMonitor / ASCII tracing / Throughput, delay, jitter, packet loss statistics

For the tiered service model I’m exploring, I can give each packet a ‘priority tier’ using DSCP values—so Gold, Silver, and Bronze traffic get different treatment at the router queues. This lets me simulate how ISPs might provide premium or throttled service tiers and measure differences in delay, loss, and throughput.”\*\*
