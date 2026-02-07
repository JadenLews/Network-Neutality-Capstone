/*
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/netanim-module.h"
#include "ns3/mobility-module.h"
#include "ns3/traffic-control-module.h"

#include "ns3/ipv4-header.h"
#include "ns3/udp-header.h"
#include "ns3/ipv4-queue-disc-item.h"

#include <cstdlib>   // rand, srand, RAND_MAX
#include <ctime>     // time
#include <sstream>   // ostringstream
#include <iostream>
#include <fstream>
#include <sstream>
#include <map>
#include "ns3/traffic-control-module.h"
#include "ns3/queue-disc.h"
#include "ns3/address.h"
#include "ns3/inet-socket-address.h"
#include "ns3/queue-size.h"

using namespace ns3;
static std::vector<Ipv4Address> g_dcAddrs;
static std::vector<Ipv4Address> g_ispAddrs;
static std::vector<Ipv4Address> g_clientAddrs;


NS_LOG_COMPONENT_DEFINE("TieredBackboneDemo");



enum TrafficKind
{
  TRAFFIC_WEB = 0,   // bursty, moderate packets
  TRAFFIC_VIDEO,     // large, frequent packets
  TRAFFIC_VOICE      // small packets, regular-ish
};

struct TrafficParams
{
  uint32_t packetSize;   // bytes
  double meanIat;        // mean inter-arrival (seconds)
};

static std::map<uint32_t, TrafficKind> g_kindByIp;




// Simple mapping of kind -> parameters
static TrafficParams
GetParamsForKind(TrafficKind kind)
{
  TrafficParams p;
  switch (kind)
    {
    case TRAFFIC_WEB:
      p.packetSize = 600;
      p.meanIat    = 0.02;   // was 0.02  → slower (lower rate)
      break;

    case TRAFFIC_VIDEO:
      p.packetSize = 700;
      p.meanIat    = 0.1;   // was 0.015 → slower
      break;

    case TRAFFIC_VOICE:
      p.packetSize = 200;
      p.meanIat    = 0.15;   // slower as well
      break;
    }
  return p;
}

// ----------------------------------------------------------------------
// Rx tracer: logs time, src IP, size, kind for received packets
// ----------------------------------------------------------------------

static void
RxTracer(Ptr<const Packet> packet, const Address &from)
{
  double t = Simulator::Now().GetSeconds();

  InetSocketAddress addr = InetSocketAddress::ConvertFrom(from);
  Ipv4Address src = addr.GetIpv4();
  uint16_t srcPort = addr.GetPort(); // optional, if you care
  (void) srcPort;

  // Look up traffic kind from src address (same map as drops)
  std::string kindStr = "unknown";
  auto it = g_kindByIp.find(src.Get());
  if (it != g_kindByIp.end())
    {
      switch (it->second)
        {
        case TRAFFIC_WEB:   kindStr = "web";   break;
        case TRAFFIC_VIDEO: kindStr = "video"; break;
        case TRAFFIC_VOICE: kindStr = "voice"; break;
        }
    }

  std::cout << "RECV,"
            << "time=" << t << ","
            << "src=" << src << ","
            << "size=" << packet->GetSize() << ","
            << "kind=" << kindStr
            << std::endl;
}

// Randomly choose a traffic kind for a client
static TrafficKind
RandomTrafficKind()
{
  double r = static_cast<double>(rand()) / RAND_MAX;

  // Example: 40% web, 25% video, 35% voice
  if (r < 0.40)          return TRAFFIC_WEB;
  else if (r < 0.65)     return TRAFFIC_VOICE;
  else                   return TRAFFIC_VIDEO;
}
// ----------------------------------------------------------------------
// Drop tracer: logs time, size, src/dst IP and DSCP for IPv4 packets
// ----------------------------------------------------------------------

static void
DropTracer(Ptr<const QueueDiscItem> item)
{
  double t = Simulator::Now().GetSeconds();
  uint32_t size = item->GetPacket()->GetSize();

  Ptr<const Ipv4QueueDiscItem> ipv4Item =
      DynamicCast<const Ipv4QueueDiscItem>(item);

  if (!ipv4Item)
    {
      // Non-IPv4 traffic (e.g., ARP) being dropped.
      std::cout << "DROP,"
                << "time=" << t << ","
                << "src=0.0.0.0,"
                << "dst=0.0.0.0,"
                << "dscp=0,"
                << "size=" << size << ","
                << "kind=unknown"
                << std::endl;
      return;
    }

  const Ipv4Header &ip = ipv4Item->GetHeader();
  Ipv4Address src = ip.GetSource();
  Ipv4Address dst = ip.GetDestination();

  // Extract DSCP from ToS (upper 6 bits)
  uint8_t tos  = ip.GetTos();
  uint8_t dscp = (tos & 0xfc) >> 2;

  // 🔹 Look up traffic kind from src address
  std::string kindStr = "unknown";
  auto it = g_kindByIp.find(src.Get());
  if (it != g_kindByIp.end())
    {
      switch (it->second)
        {
        case TRAFFIC_WEB:   kindStr = "web";   break;
        case TRAFFIC_VIDEO: kindStr = "video"; break;
        case TRAFFIC_VOICE: kindStr = "voice"; break;
        }
    }

  std::cout << "DROP,"
            << "time=" << t << ","
            << "src=" << src << ","
            << "dst=" << dst << ","
            << "dscp=" << static_cast<uint32_t>(dscp) << ","
            << "size=" << size << ","
            << "kind=" << kindStr
            << std::endl;
}

// ----------------------------------------------------------------------
// Helper: get a "real" global IPv4 address from a node
// ----------------------------------------------------------------------

static Ipv4Address
GetFirstGlobalAddress(Ptr<Node> node)
{
  Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
  for (uint32_t i = 0; i < ipv4->GetNInterfaces(); ++i)
    {
      for (uint32_t a = 0; a < ipv4->GetNAddresses(i); ++a)
        {
          Ipv4InterfaceAddress ifa = ipv4->GetAddress(i, a);
          if (ifa.GetScope() == Ipv4InterfaceAddress::GLOBAL &&
              ifa.GetLocal() != Ipv4Address("127.0.0.1"))
            {
              return ifa.GetLocal();
            }
        }
    }
  return Ipv4Address::GetAny();
}

// ----------------------------------------------------------------------
// Helper: get primary global IPv4 address from a node
// ----------------------------------------------------------------------

static bool
GetPrimaryGlobalIpv4(Ptr<Node> node, Ipv4Address &addr)
{
  Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
  if (!ipv4)
    {
      return false;
    }

  for (uint32_t i = 0; i < ipv4->GetNInterfaces(); ++i)
    {
      for (uint32_t a = 0; a < ipv4->GetNAddresses(i); ++a)
        {
          Ipv4InterfaceAddress ifa = ipv4->GetAddress(i, a);
          if (ifa.GetScope() == Ipv4InterfaceAddress::GLOBAL &&
              ifa.GetLocal() != Ipv4Address("127.0.0.1"))
            {
              addr = ifa.GetLocal();
              return true;
            }
        }
    }
  return false;
}



static void
DumpClientTierMap(const std::vector<Ptr<Node>> &premiumClients,
                  const std::vector<Ptr<Node>> &midClients,
                  const std::vector<Ptr<Node>> &basicClients,
                  const std::string &filename = "client_tiers.csv")
{
  std::ofstream out(filename.c_str());
  if (!out.is_open())
    {
      std::cerr << "Could not open " << filename << " for writing\n";
      return;
    }

  out << "nodeId,ip,tier\n";

  auto dumpTier = [&](const std::vector<Ptr<Node>> &nodes,
                      const std::string &tier)
    {
      for (auto node : nodes)
        {
          Ipv4Address addr;
          if (GetPrimaryGlobalIpv4(node, addr))
            {
              std::ostringstream oss;
              addr.Print(oss);
              out << node->GetId() << "," << oss.str() << "," << tier << "\n";
            }
        }
    };

  dumpTier(premiumClients, "premium");
  dumpTier(midClients, "mid");
  dumpTier(basicClients, "basic");

  out.close();
  std::cout << "Wrote client tier map to " << filename << std::endl;
}


static void
GenerateStochasticUdp(Ptr<Socket> socket,
                      uint32_t packetSize,
                      Ptr<RandomVariableStream> iatRv,
                      Time stopTime,
                      uint16_t tierPort,
                      Ipv4Address selfAddr)
{
  if (Simulator::Now() >= stopTime)
    {
      return;
    }

  // --- Choose destination category stochastically ---
  double r = static_cast<double>(std::rand()) / RAND_MAX;
  std::vector<Ipv4Address> const *pool = nullptr;

  if (r < 0.7 && !g_dcAddrs.empty())
    {
      pool = &g_dcAddrs;
    }
  else if (r < 0.9 && !g_ispAddrs.empty())
    {
      pool = &g_ispAddrs;
    }
  else if (!g_clientAddrs.empty())
    {
      pool = &g_clientAddrs;
    }
  else if (!g_dcAddrs.empty())
    {
      pool = &g_dcAddrs;
    }

  Ipv4Address dstIp = Ipv4Address("0.0.0.0");
  if (pool && !pool->empty())
    {
      uint32_t idx = std::rand() % pool->size();
      dstIp = (*pool)[idx];

      if (pool == &g_clientAddrs && dstIp == selfAddr && pool->size() > 1)
        {
          idx = (idx + 1) % pool->size();
          dstIp = (*pool)[idx];
        }
    }

  InetSocketAddress dst(dstIp, tierPort);

  // 🔹 Figure out traffic kind for this sender
  std::string kindStr = "unknown";
  auto it = g_kindByIp.find(selfAddr.Get());
  if (it != g_kindByIp.end())
    {
      switch (it->second)
        {
        case TRAFFIC_WEB:   kindStr = "web";   break;
        case TRAFFIC_VIDEO: kindStr = "video"; break;
        case TRAFFIC_VOICE: kindStr = "voice"; break;
        }
    }

  // 🔹 Log the SEND
  double t = Simulator::Now().GetSeconds();
  std::cout << "SEND,"
            << "time=" << t << ","
            << "src=" << selfAddr << ","
            << "dst=" << dstIp << ","
            << "size=" << packetSize << ","
            << "kind=" << kindStr
            << std::endl;

  // Send one packet to chosen destination
  socket->SendTo(Create<Packet>(packetSize), 0, dst);

  // --- Draw next inter-arrival (seconds) ---
  double gap = iatRv->GetValue();
  if (gap < 0.000001)
    {
      gap = 0.000001;
    }

    // Occasionally insert a long pause so queues can drain
double r_pause = static_cast<double>(std::rand()) / RAND_MAX;
if (r_pause < 0.02)   // 2% of packets trigger a "quiet period"
  {
    double extra = 0.5 + 0.5 * (static_cast<double>(std::rand()) / RAND_MAX);
    gap += extra;  // extra 0.5–1.0 seconds idle
  }

  Simulator::Schedule(Seconds(gap),
                      &GenerateStochasticUdp,
                      socket,
                      packetSize,
                      iatRv,
                      stopTime,
                      tierPort,
                      selfAddr);
}



// ---------------------------- DSCP → priority filter ----------------------------

class DscpPacketFilter : public PacketFilter
{
public:
  static TypeId GetTypeId(void)
  {
    static TypeId tid = TypeId("ns3::DscpPacketFilter")
      .SetParent<PacketFilter>()
      .SetGroupName("TrafficControl");
    return tid;
  }

private:
  // Only classify IPv4 queue items
  virtual bool CheckProtocol(Ptr<QueueDiscItem> item) const override
  {
    Ptr<Ipv4QueueDiscItem> ipv4Item = DynamicCast<Ipv4QueueDiscItem>(item);
    return (ipv4Item != nullptr);
  }

  // Return traffic class index: 0 = premium, 1 = mid, 2 = basic
  virtual int32_t DoClassify(Ptr<QueueDiscItem> item) const override
  {
    Ptr<Ipv4QueueDiscItem> ipv4Item = DynamicCast<Ipv4QueueDiscItem>(item);
    if (!ipv4Item)
      {
        return -1;  // no classification
      }

    const Ipv4Header &ip = ipv4Item->GetHeader();
    uint8_t tos  = ip.GetTos();
    uint8_t dscp = (tos & 0xfc) >> 2;   // upper 6 bits

    // Map DSCP → class index
    if (dscp == 0)      // premium
      {
        return 0;
      }
    else if (dscp == 8) // mid
      {
        return 1;
      }
    else if (dscp == 16) // basic
      {
        return 2;
      }

    // Anything else: no decision (falls back to default behavior)
    return -1;
  }
};






// ----------------------------------------------------------------------
// main()
// ----------------------------------------------------------------------

int
main(int argc, char* argv[])
{
  int DC_Count     = 1;
  int ISP_Count    = 3;   // ISPs per DC
  int Client_Count = 100;   // clients per ISP

  // tiers: we’ll randomly assign clients to mid/basic; premium is whatever
  float mid_percent   = 0.3;
  float basic_percent = 0.5;  // more low-tier users
  bool usePrio = true;

  // 🔹 New: seed for reproducible runs
uint32_t seed = 12345;  // default
CommandLine cmd(__FILE__);
cmd.AddValue("dcs", "Number of data centers", DC_Count);
cmd.AddValue("isps", "ISPs per data center", ISP_Count);
cmd.AddValue("clients", "Clients per ISP", Client_Count);
cmd.AddValue("seed", "Random seed for reproducible runs", seed);

cmd.AddValue("midPercent",   "Fraction of clients that are mid tier (0–1)", mid_percent);
cmd.AddValue("basicPercent", "Fraction of clients that are basic tier (0–1)", basic_percent);
cmd.AddValue("usePrio",      "Enable priority queueing on ISP-DC links (1=yes,0=no)", usePrio);
cmd.Parse(argc, argv);

if (mid_percent < 0) mid_percent = 0;
if (basic_percent < 0) basic_percent = 0;
if (mid_percent + basic_percent > 1.0f)
  {
    float total = mid_percent + basic_percent;
    mid_percent   /= total;
    basic_percent /= total;
  }

// Use user-provided seed for both ns-3 RNG and C RNG
RngSeedManager::SetSeed(seed);
std::srand(seed);
std::cout << "Using RNG seed = " << seed << std::endl;              // std::rand() calls we use


  Time::SetResolution(Time::NS);
  LogComponentEnable("UdpEchoClientApplication", LOG_LEVEL_INFO);
  LogComponentEnable("UdpEchoServerApplication", LOG_LEVEL_INFO);

  // ------------ Connection specs ------------
  InternetStackHelper stack;
  PointToPointHelper  dcP2P, ispP2P, clientP2P;

// DC–DC backbone (not the bottleneck)
dcP2P.SetDeviceAttribute("DataRate", StringValue("50Mbps"));
dcP2P.SetChannelAttribute("Delay",   StringValue("2ms"));

// ISP ↔ DC (PRIMARY BOTTLENECK)
ispP2P.SetDeviceAttribute("DataRate", StringValue("5Mbps"));
ispP2P.SetChannelAttribute("Delay",   StringValue("10ms"));

// Client ↔ ISP (faster than bottleneck so they don't choke)
clientP2P.SetDeviceAttribute("DataRate", StringValue("50Mbps"));
clientP2P.SetChannelAttribute("Delay",   StringValue("4ms"));

  // Queueing: priority queue on ISP ↔ DC links
TrafficControlHelper tchPrio;
TrafficControlHelper tchFifo;  // for the no-priority case

// Set up a PrioQueueDisc with a priomap for 3 bands (premium=0, mid=1, basic=2).
// The Priomap maps packet priority values to bands. We use 16 values (0-15) here:
//  - Priority 0 -> band 0 (premium)
//  - Priority 1 -> band 1 (mid)
//  - Priority 2 and above -> band 2 (basic)
// ----- Priority queue setup (same as you had, just moved to tchPrio) -----
uint16_t prioHandle = tchPrio.SetRootQueueDisc(
    "ns3::PrioQueueDisc",
    "Priomap",
    StringValue("0 1 2 2 2 2 2 2 2 2 2 2 2 2 2 2")
);

// **Add three queue disc classes (bands) to the PrioQueueDisc: premium, mid, basic.**
TrafficControlHelper::ClassIdList classIds = tchPrio.AddQueueDiscClasses(
    prioHandle, 
    3,
    "ns3::QueueDiscClass"
);

// **Attach a FIFO queue disc to each class (band).**
tchPrio.AddChildQueueDisc(prioHandle, classIds[0], "ns3::FifoQueueDisc"); // premium
tchPrio.AddChildQueueDisc(prioHandle, classIds[1], "ns3::FifoQueueDisc"); // mid
tchPrio.AddChildQueueDisc(prioHandle, classIds[2], "ns3::FifoQueueDisc"); // basic

// Limit the device queue size so that most buffering happens in the QueueDisc
Config::SetDefault("ns3::DropTailQueue<Packet>::MaxSize", StringValue("1p"));
Config::SetDefault("ns3::FifoQueueDisc::MaxSize", StringValue("50p"));

uint16_t fifoHandle = tchFifo.SetRootQueueDisc(
    "ns3::FifoQueueDisc",
    "MaxSize", StringValue("50p")   // <= total buffering for no-prio case
);
(void) fifoHandle;

  // tier ports
  uint16_t premiumPort = 9000;
  uint16_t midPort     = 9001;
  uint16_t basicPort   = 9002;

  ApplicationContainer sinkApps;

  // sinks (same on every DC and ISP)
  PacketSinkHelper premiumSink("ns3::UdpSocketFactory",
      InetSocketAddress(Ipv4Address::GetAny(), premiumPort));
  PacketSinkHelper midSink("ns3::UdpSocketFactory",
      InetSocketAddress(Ipv4Address::GetAny(), midPort));
  PacketSinkHelper basicSink("ns3::UdpSocketFactory",
      InetSocketAddress(Ipv4Address::GetAny(), basicPort));

  // address spaces
Ipv4AddressHelper dcAddr;     dcAddr.SetBase("10.2.1.0",  "255.255.255.0");  // DC–DC links
Ipv4AddressHelper ispAddr;    ispAddr.SetBase("10.20.1.0","255.255.255.0");  // ISP–DC links
Ipv4AddressHelper clientAddr; clientAddr.SetBase("10.50.1.0","255.255.255.0"); // client–ISP links

  // ------------ Data centers ------------
  NodeContainer dcs;
  dcs.Create(DC_Count);
  stack.Install(dcs);

  // full-mesh DC backbone
  for (int a = 0; a < DC_Count; ++a)
    {
      for (int b = a + 1; b < DC_Count; ++b)
        {
          NodeContainer pair(dcs.Get(a), dcs.Get(b));
          NetDeviceContainer devs = dcP2P.Install(pair);
          dcAddr.Assign(devs);
          dcAddr.NewNetwork();
        }
    }

 // ------------ ISPs per DC ------------
std::vector<NodeContainer> ispGroups(DC_Count);
std::vector<NetDeviceContainer> ispDcDevices;

for (int i = 0; i < DC_Count; ++i)
{
  // CREATE the ISP nodes for this DC
  ispGroups[i].Create(ISP_Count);
  stack.Install(ispGroups[i]);

  for (int j = 0; j < ISP_Count; ++j)
    {
      // Connect ISP j to DC i
      NodeContainer link(ispGroups[i].Get(j), dcs.Get(i));
      NetDeviceContainer devs = ispP2P.Install(link);
      ispDcDevices.push_back(devs);

      QueueDiscContainer qdiscs;

      if (usePrio)
        {
          // ---------- WITH PRIORITY (your current behavior) ----------
          qdiscs = tchPrio.Install(devs);

          for (uint32_t qi = 0; qi < qdiscs.GetN(); ++qi)
            {
              Ptr<QueueDisc> root = qdiscs.Get(qi);
              Ptr<PrioQueueDisc> prio = DynamicCast<PrioQueueDisc>(root);
              NS_ASSERT_MSG(prio, "Root queue disc is not PrioQueueDisc");

              uint32_t nClasses = prio->GetNQueueDiscClasses();
              std::cout << "PrioQueueDisc on ISP-DC link has "
                        << nClasses << " queue classes\n";

              // Set per-band queue sizes
              for (uint32_t c = 0; c < nClasses; ++c)
                {
                  Ptr<QueueDiscClass> cls = prio->GetQueueDiscClass(c);
                  Ptr<QueueDisc> q = cls->GetQueueDisc();
                  if (!q) continue;

                  if (c == 0)
                    {
                      // premium
                      q->SetAttribute("MaxSize",
                                      QueueSizeValue(QueueSize("200p")));
                    }
                  else if (c == 1)
                    {
                      // mid
                      q->SetAttribute("MaxSize",
                                      QueueSizeValue(QueueSize("100p")));
                    }
                  else if (c == 2)
                    {
                      // basic
                      q->SetAttribute("MaxSize",
                                      QueueSizeValue(QueueSize("100p")));
                    }
                }

              // DSCP-based classifier
              Ptr<DscpPacketFilter> pf = CreateObject<DscpPacketFilter>();
              prio->AddPacketFilter(pf);

              // Drop tracer
              prio->TraceConnectWithoutContext("Drop",
                                               MakeCallback(&DropTracer));
            }
        }
      else
        {
          // ---------- NO PRIORITY: simple FIFO QueueDisc ----------
          qdiscs = tchFifo.Install(devs);

          for (uint32_t qi = 0; qi < qdiscs.GetN(); ++qi)
            {
              Ptr<QueueDisc> root = qdiscs.Get(qi);

              // You can still trace drops even in FIFO-only mode
              root->TraceConnectWithoutContext("Drop",
                                               MakeCallback(&DropTracer));
            }

          // (No DSCP classifier, no bands/classes here)
        }

      ispAddr.Assign(devs);
      ispAddr.NewNetwork();
    }
}

  // ------------ Clients per ISP + tier assignment ------------

  std::vector<std::vector<NodeContainer>> clients(
      DC_Count, std::vector<NodeContainer>(ISP_Count));

  std::vector<Ptr<Node>> premiumClients;
  std::vector<Ptr<Node>> midClients;
  std::vector<Ptr<Node>> basicClients;

  for (int i = 0; i < DC_Count; ++i)
    {
      for (int j = 0; j < ISP_Count; ++j)
        {
          clients[i][j].Create(Client_Count);
          stack.Install(clients[i][j]);

          for (int k = 0; k < Client_Count; ++k)
            {
              Ptr<Node> cli = clients[i][j].Get(k);

              // Random tier assignment (basic / mid / premium)
              double r = static_cast<double>(rand()) / RAND_MAX;

              if (r >= mid_percent + basic_percent)
                {
                  premiumClients.push_back(cli);
                }
              else if (r >= basic_percent)
                {
                  midClients.push_back(cli);
                }
              else
                {
                  basicClients.push_back(cli);
                }

              // connect client to ISP j of DC i
              NodeContainer link(cli, ispGroups[i].Get(j));
              NetDeviceContainer devs = clientP2P.Install(link);
              clientAddr.Assign(devs);
              clientAddr.NewNetwork();

              sinkApps.Add(premiumSink.Install(cli));
            sinkApps.Add(midSink.Install(cli));
            sinkApps.Add(basicSink.Install(cli));
            }
        }
    }

  // ------------ Routing ------------
  Ipv4GlobalRoutingHelper::PopulateRoutingTables();

  // ------------ NetAnim + layout ------------
  AnimationInterface anim("dc_triangle.xml");
  MobilityHelper mob;
  mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");

  // pcap traces
  dcP2P.EnablePcapAll("dc_backbone");
  ispP2P.EnablePcapAll("isp_links");
  clientP2P.EnablePcapAll("client_links");

  // mobility on everything
  mob.Install(dcs);
  for (auto &g : ispGroups)   mob.Install(g);
  for (auto &row : clients)
    for (auto &g : row)       mob.Install(g);

  // layout parameters
  const double DC_SPREAD = 30.0;
  const double DC_Y      = 20.0;
  const double ISP_Y     = 50.0;
  const double CL_STARTY = 65.0;
  const double CL_DY     = 6.0;

  for (int i = 0; i < DC_Count; ++i)
    {
      double baseX = 20.0 + i * DC_SPREAD;

      // sinks at each DC
      sinkApps.Add(premiumSink.Install(dcs.Get(i)));
      sinkApps.Add(midSink.Install(dcs.Get(i)));
      sinkApps.Add(basicSink.Install(dcs.Get(i)));

      anim.UpdateNodeDescription(dcs.Get(i),
          ("DC-" + std::to_string(i)).c_str());
      anim.SetConstantPosition(dcs.Get(i), baseX, DC_Y);

      for (int j = 0; j < ISP_Count; ++j)
        {
          sinkApps.Add(premiumSink.Install(ispGroups[i].Get(j)));
          sinkApps.Add(midSink.Install(ispGroups[i].Get(j)));
          sinkApps.Add(basicSink.Install(ispGroups[i].Get(j)));

          double frac = (j + 1.0) / (ISP_Count + 1.0);
          double xISP = baseX - (DC_SPREAD * 0.5) + frac * DC_SPREAD;

          Ptr<Node> isp = ispGroups[i].Get(j);
          anim.UpdateNodeDescription(isp,
              ("ISP-" + std::to_string(i) + "." + std::to_string(j)).c_str());
          anim.SetConstantPosition(isp, xISP, ISP_Y);

          for (int k = 0; k < Client_Count; ++k)
            {
              Ptr<Node> cli = clients[i][j].Get(k);
              anim.UpdateNodeDescription(cli,
                ("Client " + std::to_string(i) + "." +
                 std::to_string(j) + "." +
                 std::to_string(k)).c_str());
              anim.SetConstantPosition(cli, xISP,
                                       CL_STARTY + (k + 1) * CL_DY);
            }
        }
    }




    // --- Build global lists of DC / ISP / client addresses for stochastic destinations ---

// DC addresses
for (int i = 0; i < DC_Count; ++i)
{
  Ipv4Address addr;
  if (GetPrimaryGlobalIpv4(dcs.Get(i), addr))
    {
      g_dcAddrs.push_back(addr);
    }
}

// ISP addresses
for (int i = 0; i < DC_Count; ++i)
{
  for (int j = 0; j < ISP_Count; ++j)
    {
      Ipv4Address addr;
      if (GetPrimaryGlobalIpv4(ispGroups[i].Get(j), addr))
        {
          g_ispAddrs.push_back(addr);
        }
    }
}

// Client addresses
for (int i = 0; i < DC_Count; ++i)
{
  for (int j = 0; j < ISP_Count; ++j)
    {
      for (int k = 0; k < Client_Count; ++k)
        {
          Ipv4Address addr;
          if (GetPrimaryGlobalIpv4(clients[i][j].Get(k), addr))
            {
              g_clientAddrs.push_back(addr);
            }
        }
    }
}





  // Color-code tiers: premium = green, mid = yellow, basic = red
  for (auto cli : premiumClients)
    {
      anim.UpdateNodeColor(cli, 46, 204, 113);   // green
    }
  for (auto cli : midClients)
    {
      anim.UpdateNodeColor(cli, 241, 196, 15);   // yellow
    }
  for (auto cli : basicClients)
    {
      anim.UpdateNodeColor(cli, 231, 76, 60);    // red
    }

  sinkApps.Start(Seconds(0.5));
  sinkApps.Stop(Seconds(30.0));

  // re-populate routing (safe but redundant)
  Ipv4GlobalRoutingHelper::PopulateRoutingTables();
  DumpClientTierMap(premiumClients, midClients, basicClients);

  // pick a real address on the last DC as the “server”
  Ipv4Address serverAddr = GetFirstGlobalAddress(dcs.Get(DC_Count - 1));
  NS_ASSERT_MSG(serverAddr != Ipv4Address::GetAny(),
                "No global address on server DC");



  // ------------ traffic with DSCP per tier (TCP + stochastic) ------------
  {
    Time startTime   = Seconds(1.0);
    Time stopTime  = Seconds(30.0);

    Ptr<UniformRandomVariable> jitterRv = CreateObject<UniformRandomVariable>();
  jitterRv->SetAttribute("Min", DoubleValue(0.0));
  jitterRv->SetAttribute("Max", DoubleValue(0.5));


  Ptr<UniformRandomVariable> loadRv = CreateObject<UniformRandomVariable>();
loadRv->SetAttribute("Min", DoubleValue(0.8));   // 0.8x
loadRv->SetAttribute("Max", DoubleValue(3.0));   // to 3x mean IAT (slower)


    // PREMIUM: highest priority → DSCP = 0 → ToS 0x00
for (auto cli : premiumClients)
  {
    TrafficKind kind     = RandomTrafficKind();
    TrafficParams params = GetParamsForKind(kind);

    Ptr<Socket> sock = Socket::CreateSocket(cli, UdpSocketFactory::GetTypeId());
    sock->SetIpTos(0x00);  // DSCP 0 -> class 0

    // get this client’s own IP (for avoiding self in client pool)
    Ipv4Address selfAddr;
    bool ok = GetPrimaryGlobalIpv4(cli, selfAddr);
    if (!ok)
      {
        continue; // should not happen, but be safe
      }

      g_kindByIp[selfAddr.Get()] = kind;

double loadFactor = loadRv->GetValue(); 

// Target mean inter-arrival
double meanIat = params.meanIat * loadFactor;

// Pareto parameters
double alpha = 1.5;  // shape (>1 so mean is finite)
double xm    = meanIat * (alpha - 1.0) / alpha;  // scale

Ptr<ParetoRandomVariable> iatRv = CreateObject<ParetoRandomVariable>();
iatRv->SetAttribute("Scale", DoubleValue(xm));
iatRv->SetAttribute("Shape", DoubleValue(alpha));
// Optional: keep crazy gaps from getting *too* huge
iatRv->SetAttribute("Bound", DoubleValue(5.0 * meanIat));

    double jitter = jitterRv->GetValue(); // random stagger

    Simulator::Schedule(startTime + Seconds(jitter),
                        &GenerateStochasticUdp,
                        sock,
                        params.packetSize,
                        iatRv,
                        stopTime,
                        premiumPort,    // <--- tier port
                        selfAddr);
  }

for (auto cli : midClients)
  {
    TrafficKind kind     = RandomTrafficKind();
    TrafficParams params = GetParamsForKind(kind);

    Ptr<Socket> sock = Socket::CreateSocket(cli, UdpSocketFactory::GetTypeId());
    sock->SetIpTos(0x20);  // DSCP 8 -> class 1

    Ipv4Address selfAddr;
    if (!GetPrimaryGlobalIpv4(cli, selfAddr))
      {
        continue;
      }

      g_kindByIp[selfAddr.Get()] = kind;


double loadFactor = loadRv->GetValue(); 

// Target mean inter-arrival
double meanIat = params.meanIat * loadFactor;

// Pareto parameters
double alpha = 1.5;  // shape (>1 so mean is finite)
double xm    = meanIat * (alpha - 1.0) / alpha;  // scale

Ptr<ParetoRandomVariable> iatRv = CreateObject<ParetoRandomVariable>();
iatRv->SetAttribute("Scale", DoubleValue(xm));
iatRv->SetAttribute("Shape", DoubleValue(alpha));
// Optional: keep crazy gaps from getting *too* huge
iatRv->SetAttribute("Bound", DoubleValue(5.0 * meanIat));

    double jitter = jitterRv->GetValue();

    Simulator::Schedule(startTime + Seconds(jitter),
                        &GenerateStochasticUdp,
                        sock,
                        params.packetSize,
                        iatRv,
                        stopTime,
                        midPort,        // <---
                        selfAddr);
  }

for (auto cli : basicClients)
  {
    TrafficKind kind     = RandomTrafficKind();
    TrafficParams params = GetParamsForKind(kind);

    Ptr<Socket> sock = Socket::CreateSocket(cli, UdpSocketFactory::GetTypeId());
    sock->SetIpTos(0x40);  // DSCP 16 -> class 2

    Ipv4Address selfAddr;
    if (!GetPrimaryGlobalIpv4(cli, selfAddr))
      {
        continue;
      }

      g_kindByIp[selfAddr.Get()] = kind;


double loadFactor = loadRv->GetValue(); 

// Target mean inter-arrival
double meanIat = params.meanIat * loadFactor;

// Pareto parameters
double alpha = 1.5;  // shape (>1 so mean is finite)
double xm    = meanIat * (alpha - 1.0) / alpha;  // scale

Ptr<ParetoRandomVariable> iatRv = CreateObject<ParetoRandomVariable>();
iatRv->SetAttribute("Scale", DoubleValue(xm));
iatRv->SetAttribute("Shape", DoubleValue(alpha));
// Optional: keep crazy gaps from getting *too* huge
iatRv->SetAttribute("Bound", DoubleValue(5.0 * meanIat));

    double jitter = jitterRv->GetValue();

    Simulator::Schedule(startTime + Seconds(jitter),
                        &GenerateStochasticUdp,
                        sock,
                        params.packetSize,
                        iatRv,
                        stopTime,
                        basicPort,      // <---
                        selfAddr);
  }
  }






  anim.SetBackgroundImage(
      "/Users/jaden/projects/Networks/ns-3.46/scratch/white.jpg",
      0, 0, 1.0, 1.0, 1.0);
  anim.EnablePacketMetadata(true);

    sinkApps.Start(Seconds(0.5));
  sinkApps.Stop(Seconds(30.0));

  // Connect Rx trace to all PacketSink apps
  for (uint32_t i = 0; i < sinkApps.GetN(); ++i)
    {
      Ptr<Application> app = sinkApps.Get(i);
      Ptr<PacketSink> sink = DynamicCast<PacketSink>(app);
      if (sink)
        {
          sink->TraceConnectWithoutContext("Rx", MakeCallback(&RxTracer));
        }
    }

  // re-populate routing (safe but redundant)
  Ipv4GlobalRoutingHelper::PopulateRoutingTables();
  DumpClientTierMap(premiumClients, midClients, basicClients);

  Simulator::Stop(Seconds(30.0));
  Simulator::Run();
  Simulator::Destroy();

  return 0;
} 