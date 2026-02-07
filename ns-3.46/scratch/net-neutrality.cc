/*
 * Net Neutrality Simulation (Downlink)
 * DC -> ISP (Bottleneck) -> Clients
 */

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/netanim-module.h"
#include "ns3/mobility-module.h"
#include "ns3/traffic-control-module.h"
#include "ns3/flow-monitor-module.h"

#include "ns3/ipv4-header.h"
#include "ns3/udp-header.h"
#include "ns3/ipv4-queue-disc-item.h"

#include <cstdlib>
#include <ctime>
#include <sstream>
#include <iostream>
#include <fstream>
#include <map>
#include <vector>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("NetNeutralityDownlink");

// --- Global Tier Lookups ---
enum Tier { TIER_PREMIUM, TIER_MID, TIER_BASIC };
static std::map<uint32_t, Tier> g_tierByClientIp; // Map Client IP (as int) to Tier

// --- Traffic Parameters ---
struct TrafficParams
{
  uint32_t packetSize; 
  double meanIat;      
};

static TrafficParams GetParamsForTier(Tier t)
{
    // Simulate: Premium users watch 4K (heavy), Basic watch 480p (light)
    // Or: Everyone tries to watch high quality, but Tiers dictate priority.
    // Let's assume everyone tries to pull Video traffic.
    TrafficParams p;
    p.packetSize = 1024; // Standard video packet chunks
    p.meanIat = 0.002;   // High rate
    return p;
}

// --- Output Streams ---
std::ofstream g_dropLog;

// ----------------------------------------------------------------------
// Drop Tracer: Writes to CSV
// ----------------------------------------------------------------------
static void
DropTracer(Ptr<const QueueDiscItem> item)
{
  double t = Simulator::Now().GetSeconds();
  
  Ptr<const Ipv4QueueDiscItem> ipv4Item = DynamicCast<const Ipv4QueueDiscItem>(item);
  if (!ipv4Item) return;

  const Ipv4Header &ip = ipv4Item->GetHeader();
  Ipv4Address dst = ip.GetDestination();
  uint32_t size = item->GetPacket()->GetSize();

  // Determine Tier of the VICTIM (Destination)
  std::string tierStr = "Unknown";
  auto it = g_tierByClientIp.find(dst.Get());
  if (it != g_tierByClientIp.end()) {
      if (it->second == TIER_PREMIUM) tierStr = "Premium";
      else if (it->second == TIER_MID) tierStr = "Mid";
      else tierStr = "Basic";
  }

  // format: time, dstIP, size, tier
  g_dropLog << t << "," << dst << "," << size << "," << tierStr << std::endl;
}

// ----------------------------------------------------------------------
// Traffic Generator (Runs on DC, sends to Clients)
// ----------------------------------------------------------------------
static void
GenerateDownlinkTraffic(Ptr<Socket> socket,
                        std::vector<Ipv4Address> targetClients,
                        Time stopTime)
{
  if (Simulator::Now() >= stopTime) return;

  // 1. Pick a random client from the list
  if (targetClients.empty()) return;
  int idx = rand() % targetClients.size();
  Ipv4Address dstIp = targetClients[idx];

  // 2. Determine Tier to set DSCP
  Tier t = TIER_BASIC; // Default
  auto it = g_tierByClientIp.find(dstIp.Get());
  if (it != g_tierByClientIp.end()) {
      t = it->second;
  }

  // 3. Set ToS based on Tier (Sender-side tagging)
  // Premium = 0x00 (High Prio in our map), Mid = 0x20, Basic = 0x40
  // Note: PrioQueueDisc map in main() defines priority.
  // 0x00 (DSCP 0) -> Class 0 (Highest)
  // 0x20 (DSCP 8) -> Class 1
  // 0x40 (DSCP 16)-> Class 2
  if (t == TIER_PREMIUM) socket->SetIpTos(0x00);
  else if (t == TIER_MID) socket->SetIpTos(0x20);
  else socket->SetIpTos(0x40);

  // 4. Send Packet
  TrafficParams p = GetParamsForTier(t);
  InetSocketAddress dst(dstIp, 9000); // Port 9000 for everyone
  socket->SendTo(Create<Packet>(p.packetSize), 0, dst);

  // 5. Schedule Next
  Ptr<ExponentialRandomVariable> expVar = CreateObject<ExponentialRandomVariable>();
  expVar->SetAttribute("Mean", DoubleValue(p.meanIat));
  Time next = Seconds(expVar->GetValue());
  
  Simulator::Schedule(next, &GenerateDownlinkTraffic, socket, targetClients, stopTime);
}

// ----------------------------------------------------------------------
// DSCP Filter (Maps Packet Header -> Queue Band)
// ----------------------------------------------------------------------
class DscpPacketFilter : public PacketFilter
{
public:
  static TypeId GetTypeId(void) {
    static TypeId tid = TypeId("ns3::DscpPacketFilter")
      .SetParent<PacketFilter>().SetGroupName("TrafficControl");
    return tid;
  }
private:
  virtual bool CheckProtocol(Ptr<QueueDiscItem> item) const override {
    return (DynamicCast<Ipv4QueueDiscItem>(item) != nullptr);
  }
  virtual int32_t DoClassify(Ptr<QueueDiscItem> item) const override {
    Ptr<Ipv4QueueDiscItem> ipv4Item = DynamicCast<Ipv4QueueDiscItem>(item);
    if (!ipv4Item) return -1;
    
    uint8_t dscp = (ipv4Item->GetHeader().GetTos() & 0xfc) >> 2;
    
    if (dscp == 0) return 0;       // Premium
    else if (dscp == 8) return 1;  // Mid
    else if (dscp == 16) return 2; // Basic
    return -1;
  }
};

// ----------------------------------------------------------------------
// Helper to get global IP
// ----------------------------------------------------------------------
static bool GetGlobalIp(Ptr<Node> node, Ipv4Address &addr)
{
  Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
  for (uint32_t i = 0; i < ipv4->GetNInterfaces(); ++i) {
    for (uint32_t a = 0; a < ipv4->GetNAddresses(i); ++a) {
      Ipv4InterfaceAddress ifa = ipv4->GetAddress(i, a);
      if (ifa.GetScope() == Ipv4InterfaceAddress::GLOBAL && ifa.GetLocal() != "127.0.0.1") {
        addr = ifa.GetLocal();
        return true;
      }
    }
  }
  return false;
}

int main(int argc, char* argv[])
{
  // --- Setup & Config ---
  std::srand(time(nullptr));
  
  uint32_t dcCount = 2;
  uint32_t ispPerDc = 2;
  uint32_t clientPerIsp = 5;
  std::string animFile = "net-neutrality.xml";

  CommandLine cmd(__FILE__);
  cmd.AddValue("clients", "Clients per ISP", clientPerIsp);
  cmd.Parse(argc, argv);

  Time::SetResolution(Time::NS);
  // --- Locate this section near the beginning of main() ---

// shrink per-device queues so buffering is in QueueDisc:
// Config::SetDefault("ns3::DropTailQueue<Packet>::MaxSize", StringValue("1p")); // <-- OLD: very small
Config::SetDefault("ns3::DropTailQueue<Packet>::MaxSize", StringValue("20p")); // <-- NEW: Use 20 packets total buffer size

// --- End of section ---

  // Open Log Files
  g_dropLog.open("drops.csv");
  g_dropLog << "Time,DstIP,Size,Tier" << std::endl;

  std::ofstream tierLog("client_tiers.csv");
  tierLog << "NodeId,IP,Tier" << std::endl;

  // --- Topology Helpers ---
  NodeContainer dcs; dcs.Create(dcCount);
  
  InternetStackHelper stack;
  stack.Install(dcs);

  PointToPointHelper p2pHigh, p2pBottle, p2pLast;
  
  // DC Backbone (High Speed)
  p2pHigh.SetDeviceAttribute("DataRate", StringValue("1Gbps"));
  p2pHigh.SetChannelAttribute("Delay", StringValue("1ms"));

  // ISP Link (Bottleneck!) - This is where we will see queueing
  p2pBottle.SetDeviceAttribute("DataRate", StringValue("2Mbps")); 
  p2pBottle.SetChannelAttribute("Delay", StringValue("20ms"));

  // Client Link
  p2pLast.SetDeviceAttribute("DataRate", StringValue("10Mbps"));
  p2pLast.SetChannelAttribute("Delay", StringValue("5ms"));

  // IP Addressing
  Ipv4AddressHelper ipv4;
  ipv4.SetBase("10.1.0.0", "255.255.255.0");

  // Traffic Control (QoS)
  TrafficControlHelper tch;
  tch.SetRootQueueDisc("ns3::PrioQueueDisc", "Priomap", StringValue("0 1 2 2 2 2 2 2 2 2 2 2 2 2 2 2"));

  // --- Build Topology ---
  std::vector<Ipv4Address> allClientIps;

  // We will store Nodes to color them later
  std::vector<Ptr<Node>> allClients;

  for (uint32_t i=0; i<dcCount; ++i) {
      // Connect DC to ISPs
      for (uint32_t j=0; j<ispPerDc; ++j) {
          NodeContainer ispNode; ispNode.Create(1);
          stack.Install(ispNode);

          // DC <-> ISP Link
          NodeContainer linkDcIsp = NodeContainer(dcs.Get(i), ispNode.Get(0));
          NetDeviceContainer devDcIsp = p2pBottle.Install(linkDcIsp);
          
          // Install QoS on this link (specifically on the DC side, facing the ISP)
          QueueDiscContainer qdiscs = tch.Install(devDcIsp);
          
          // Setup QoS Classifiers and Tracing
          for (uint32_t q=0; q<qdiscs.GetN(); ++q) {
             Ptr<QueueDisc> qd = qdiscs.Get(q);
             qd->AddPacketFilter(CreateObject<DscpPacketFilter>());
             qd->TraceConnectWithoutContext("Drop", MakeCallback(&DropTracer));
          }

          ipv4.Assign(devDcIsp);
          ipv4.NewNetwork();

          // Connect ISP to Clients
          for (uint32_t k=0; k<clientPerIsp; ++k) {
              NodeContainer clientNode; clientNode.Create(1);
              stack.Install(clientNode);
              allClients.push_back(clientNode.Get(0));

              // ISP <-> Client Link
              NodeContainer linkIspClient = NodeContainer(ispNode.Get(0), clientNode.Get(0));
              NetDeviceContainer devIspClient = p2pLast.Install(linkIspClient);
              ipv4.Assign(devIspClient);
              ipv4.NewNetwork();

              // Get Client IP and Assign Tier
              Ipv4Address clientIp;
              GetGlobalIp(clientNode.Get(0), clientIp);
              allClientIps.push_back(clientIp);

              // Random Tier Assignment
              double r = ((double) rand() / (RAND_MAX));
              Tier t;
              std::string tierName;
              if (r < 0.33) { t = TIER_PREMIUM; tierName="Premium"; }
              else if (r < 0.66) { t = TIER_MID; tierName="Mid"; }
              else { t = TIER_BASIC; tierName="Basic"; }
              
              g_tierByClientIp[clientIp.Get()] = t;
              tierLog << clientNode.Get(0)->GetId() << "," << clientIp << "," << tierName << std::endl;

              // Install Receiver (Sink) on Client
              PacketSinkHelper sink("ns3::UdpSocketFactory", InetSocketAddress(Ipv4Address::GetAny(), 9000));
              sink.Install(clientNode.Get(0));
          }
      }
  }

  Ipv4GlobalRoutingHelper::PopulateRoutingTables();

  // --- Traffic Generation (Source = DCs) ---
  for (uint32_t i=0; i<dcCount; ++i) {
      Ptr<Socket> srcSock = Socket::CreateSocket(dcs.Get(i), UdpSocketFactory::GetTypeId());
      
      // Start slightly staggered traffic
      Simulator::Schedule(Seconds(1.0 + (i*0.1)), 
                          &GenerateDownlinkTraffic, 
                          srcSock, allClientIps, Seconds(10.0));
  }

  // --- Monitoring ---
  FlowMonitorHelper flowmon;
  Ptr<FlowMonitor> monitor = flowmon.InstallAll();

  // --- NetAnim ---
  AnimationInterface anim(animFile);
  for (auto node : allClients) {
      Ipv4Address ip; GetGlobalIp(node, ip);
      Tier t = g_tierByClientIp[ip.Get()];
      if (t == TIER_PREMIUM) anim.UpdateNodeColor(node, 0, 255, 0); // Green
      else if (t == TIER_MID) anim.UpdateNodeColor(node, 255, 255, 0); // Yellow
      else anim.UpdateNodeColor(node, 255, 0, 0); // Red
  }

  // --- Run ---
  std::cout << "Running Simulation..." << std::endl;
  Simulator::Stop(Seconds(10.0));
  Simulator::Run();

  // --- Export FlowMonitor Stats ---
  monitor->CheckForLostPackets();
  monitor->SerializeToXmlFile("net_neutrality_results.xml", true, true);

  Simulator::Destroy();
  g_dropLog.close();
  tierLog.close();
  std::cout << "Done. Generated: net_neutrality_results.xml, drops.csv, client_tiers.csv" << std::endl;
  return 0;
}