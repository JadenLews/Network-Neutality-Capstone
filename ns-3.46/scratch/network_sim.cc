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

#include "ns3/flow-monitor-module.h"
#include "ns3/seq-ts-header.h"
#include <unordered_map>
#include <cmath>
#include <array>
#include <cstring>   // std::memcpy

using namespace ns3;
static std::vector<Ipv4Address> g_dcAddrs;
static std::vector<Ipv4Address> g_ispAddrs;
static std::vector<Ipv4Address> g_clientAddrs;


NS_LOG_COMPONENT_DEFINE("TieredBackboneDemo");









// ----------------------------------------------------------------------
// TRAFFIC TYPES
// ----------------------------------------------------------------------


enum TrafficKind
{
  TRAFFIC_WEB = 0,   
  TRAFFIC_VIDEO,    
  TRAFFIC_VOICE   
};

enum TransportKind
{
  TRANS_UDP = 0,
  TRANS_TCP
};

struct TrafficParams
{
  // What kind of transport to use
  TransportKind transport;

  // For UDP packetization
  uint32_t packetSizeBytes;

  // ON/OFF model (seconds)
  double meanOnSec;
  double meanOffSec;

  // During ON, how fast do we emit packets for UDP (seconds between packets)
  // (For voice this will be ~0.02s)
  double udpPktIntervalSec;

  // For TCP (web sessions)
  // Each ON burst corresponds to one "page/object download"
  // We'll draw heavy-tailed object sizes around this mean.
  uint32_t meanObjectBytes;

  // Think time between objects (OFF) is already covered by meanOffSec.
};

static std::map<uint32_t, TrafficKind> g_kindByIp;





class TrafficKindTag : public Tag
{
public:
  TrafficKindTag() : m_kind(255) {}
  explicit TrafficKindTag(uint8_t kind) : m_kind(kind) {}

  static TypeId GetTypeId(void)
  {
    static TypeId tid = TypeId("TrafficKindTag")
      .SetParent<Tag>()
      .AddConstructor<TrafficKindTag>();
    return tid;
  }

  TypeId GetInstanceTypeId(void) const override { return GetTypeId(); }

  uint32_t GetSerializedSize(void) const override { return 1; }

  void Serialize(TagBuffer i) const override { i.WriteU8(m_kind); }

  void Deserialize(TagBuffer i) override { m_kind = i.ReadU8(); }

  void Print(std::ostream &os) const override { os << "kind=" << (uint32_t)m_kind; }

  uint8_t GetKind() const { return m_kind; }

private:
  uint8_t m_kind;
};

static std::string KindToString(uint8_t k)
{
  switch (k)
    {
      case TRAFFIC_WEB:   return "web";
      case TRAFFIC_VIDEO: return "video";
      case TRAFFIC_VOICE: return "voice";
      default:            return "unknown";
    }
}







static TrafficParams
GetParamsForKind(TrafficKind kind)
{
  TrafficParams p{};
  switch (kind)
    {
    case TRAFFIC_WEB:
      // WEB: TCP sessions, heavy-tailed object sizes + think time
      p.transport          = TRANS_TCP;
      p.packetSizeBytes    = 0;          // not used for TCP
      p.meanOnSec          = 0.0;        // ON is "send N bytes", not time-based
      p.meanOffSec         = 1.2;        // think time between objects
      p.udpPktIntervalSec  = 0.0;        // not used
      p.meanObjectBytes    = 80 * 1024;  // 80KB "typical object", heavy-tailed
      break;

    case TRAFFIC_VIDEO:
      // VIDEO: UDP, bursty ON/OFF (simulate variable bitrate / I-frame bursts)
      p.transport          = TRANS_UDP;
      p.packetSizeBytes    = 1200;       // closer to MTU-ish payload
      p.meanOnSec          = 0.5;        // 1s sending bursts
      p.meanOffSec         = 1.0;        // 0.5s silence (VBR-ish)
      p.udpPktIntervalSec  = 0.02;       // ~50 packets/sec during ON
      p.meanObjectBytes    = 0;
      break;

    case TRAFFIC_VOICE:
      // VOICE: UDP, near-constant packetization, but ON/OFF for talk spurts
      p.transport          = TRANS_UDP;
      p.packetSizeBytes    = 200;        // small payload
      p.meanOnSec          = 2.0;        // average talkspurt length
      p.meanOffSec         = 1.0;        // average silence
      p.udpPktIntervalSec  = 0.02;       // 20ms packetization (classic VoIP)
      p.meanObjectBytes    = 0;
      break;
    }
  return p;
}

struct WebHdr
{
  uint32_t magic;      // constant
  uint32_t sessionId;  // unique per transaction
  uint32_t totalBytes; // payload bytes expected after header
};

static const uint32_t WEB_MAGIC = 0xC0FFEE42;
static uint32_t g_nextWebSessionId = 1;



class WebTcpServerApp : public Application
{
public:
  WebTcpServerApp() = default;

  void Setup(uint16_t port)
  {
    m_port = port;
  }

private:
  void StartApplication() override
  {
    m_listenSock = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
    InetSocketAddress local(Ipv4Address::GetAny(), m_port);
    m_listenSock->Bind(local);
    m_listenSock->Listen();

    m_listenSock->SetAcceptCallback(
      MakeCallback(&WebTcpServerApp::OnAcceptRequest, this),
      MakeCallback(&WebTcpServerApp::OnAccepted, this));
  }

  void StopApplication() override
  {
    for (auto &kv : m_states)
      {
        if (kv.first) kv.first->Close();
      }
    m_states.clear();
    if (m_listenSock) m_listenSock->Close();
  }

  bool OnAcceptRequest(Ptr<Socket>, const Address &) { return true; }

  void OnAccepted(Ptr<Socket> sock, const Address &from)
  {
    ConnState st;
    st.peer = InetSocketAddress::ConvertFrom(from).GetIpv4();
    st.startTime = Simulator::Now().GetSeconds();
    m_states[sock] = st;

    sock->SetRecvCallback(MakeCallback(&WebTcpServerApp::OnRecv, this));
    sock->SetCloseCallbacks(
      MakeCallback(&WebTcpServerApp::OnPeerClose, this),
      MakeCallback(&WebTcpServerApp::OnPeerError, this));
  }

  void OnRecv(Ptr<Socket> sock)
  {
    auto it = m_states.find(sock);
    if (it == m_states.end()) return;

    ConnState &st = it->second;

    Ptr<Packet> p;
    while ((p = sock->Recv()))
      {
        uint32_t n = p->GetSize();
        if (n == 0) continue;

        std::vector<uint8_t> buf(n);
        p->CopyData(buf.data(), n);
        st.buf.insert(st.buf.end(), buf.begin(), buf.end());

        // Parse header if not yet parsed
        if (!st.haveHdr && st.buf.size() >= sizeof(WebHdr))
          {
            WebHdr hdr;
            std::memcpy(&hdr, st.buf.data(), sizeof(WebHdr));

            if (hdr.magic != WEB_MAGIC)
              {
                // Not our protocol; you can ignore or close
                sock->Close();
                m_states.erase(sock);
                return;
              }

            st.haveHdr = true;
            st.sessionId = hdr.sessionId;
            st.expectedPayload = hdr.totalBytes;

            // remove header from buffer
            st.buf.erase(st.buf.begin(), st.buf.begin() + sizeof(WebHdr));
          }

        // Count payload bytes (everything after header)
        if (st.haveHdr)
          {
            uint32_t take = static_cast<uint32_t>(st.buf.size());
            st.recvPayload += take;
            st.buf.clear();

            if (st.recvPayload >= st.expectedPayload && !st.loggedDone)
              {
                st.loggedDone = true;
                double now = Simulator::Now().GetSeconds();
                double dur = now - st.startTime;

                std::cout << "TCP_DONE,"
                          << "time=" << now << ","
                          << "src=" << st.peer << ","
                          << "port=" << m_port << ","
                          << "session=" << st.sessionId << ","
                          << "bytes=" << st.expectedPayload << ","
                          << "dur=" << dur
                          << std::endl;

                // optional: close immediately after done
                sock->Close();
                m_states.erase(sock);
                return;
              }
          }
      }
  }

  void OnPeerClose(Ptr<Socket> sock)
  {
    m_states.erase(sock);
  }
  void OnPeerError(Ptr<Socket> sock)
  {
    m_states.erase(sock);
  }

  struct ConnState
  {
    Ipv4Address peer;
    double startTime = 0.0;

    bool haveHdr = false;
    bool loggedDone = false;

    uint32_t sessionId = 0;
    uint32_t expectedPayload = 0;
    uint32_t recvPayload = 0;

    std::vector<uint8_t> buf; // stream buffer for partial header / payload
  };

private:
  uint16_t m_port = 0;
  Ptr<Socket> m_listenSock;
  std::map<Ptr<Socket>, ConnState> m_states;
};

// ----------------------------------------------------------------------
// Rx tracer: logs time, src IP, size, kind for received packets
// ----------------------------------------------------------------------

static std::unordered_map<uint32_t, std::vector<double>> g_udpDelaysBySrc; // srcIP -> delay samples

static void
UdpRxTracerWithDelay(Ptr<const Packet> packet, const Address &from)
{
  double now = Simulator::Now().GetSeconds();
  InetSocketAddress addr = InetSocketAddress::ConvertFrom(from);
  Ipv4Address src = addr.GetIpv4();

    Ptr<Packet> copy = packet->Copy();
SeqTsHeader h;
uint32_t seq = 0;
if (copy->RemoveHeader(h) > 0)
{
  seq = h.GetSeq();
}
  if (copy->RemoveHeader(h) > 0)
    {
      // SeqTsHeader timestamp is ns-3 Time
      Time sent = h.GetTs();
      double delay = (Simulator::Now() - sent).GetSeconds();
      g_udpDelaysBySrc[src.Get()].push_back(delay);
    }

  std::string kindStr = "unknown";
  TrafficKindTag kt;
  if (packet->PeekPacketTag(kt))
    {
      kindStr = KindToString(kt.GetKind());
    }
  else
    {
      // fallback (e.g., if tag missing)
      auto it = g_kindByIp.find(src.Get());
      if (it != g_kindByIp.end())
        {
          kindStr = KindToString(static_cast<uint8_t>(it->second));
        }
    }

std::cout << "RECV,"
          << "time=" << now << ","
          << "src=" << src << ","
          << "seq=" << seq << ","
          << "size=" << packet->GetSize() << ","
          << "kind=" << kindStr
          << std::endl;
}



struct UdpFlowState : public SimpleRefCount<UdpFlowState>
{
  Ptr<Socket> sock;
  Ipv4Address selfAddr;
  uint16_t tierPort;

  TrafficKind kind;
  TrafficParams params;

  Ptr<RandomVariableStream> onRv;
  Ptr<RandomVariableStream> offRv;

  bool isOn = false;
  Time stopTime;

  Ptr<RandomVariableStream> pktGapRv;
    // Mix knobs for "dynamic content": each ON burst picks voice vs video
  double pVoice = 0.5;
  double pVideo = 0.5;
  uint32_t seq = 0;
};


static Ptr<ExponentialRandomVariable>
MakeExp(double mean)
{
  Ptr<ExponentialRandomVariable> rv = CreateObject<ExponentialRandomVariable>();
  rv->SetAttribute("Mean", DoubleValue(mean));
  return rv;
}

static void UdpOnStateStep(Ptr<UdpFlowState> st);

static void
UdpOffStateStep(Ptr<UdpFlowState> st)
{
  if (Simulator::Now() >= st->stopTime) return;

  st->isOn = false;
  double offSec = st->offRv->GetValue();
  if (offSec < 0.001) offSec = 0.001;

  Simulator::Schedule(Seconds(offSec), &UdpOnStateStep, st);
}

static void
UdpSendOne(Ptr<UdpFlowState> st)
{
  if (Simulator::Now() >= st->stopTime) return;
  if (!st->isOn) return;

  // Choose destination like your existing function does (reuse your pools)
  double r = static_cast<double>(std::rand()) / RAND_MAX;
  std::vector<Ipv4Address> const *pool = nullptr;
  if (r < 0.7 && !g_dcAddrs.empty()) pool = &g_dcAddrs;
  else if (r < 0.9 && !g_ispAddrs.empty()) pool = &g_ispAddrs;
  else pool = &g_clientAddrs;

  Ipv4Address dstIp = Ipv4Address("0.0.0.0");
  if (pool && !pool->empty())
    {
      uint32_t idx = std::rand() % pool->size();
      dstIp = (*pool)[idx];
      if (pool == &g_clientAddrs && dstIp == st->selfAddr && pool->size() > 1)
        {
          dstIp = (*pool)[(idx + 1) % pool->size()];
        }
    }

  InetSocketAddress dst(dstIp, st->tierPort);
  // Put a send timestamp into the UDP packet (for one-way delay)
SeqTsHeader h;
h.SetSeq(st->seq++);
Ptr<Packet> p = Create<Packet>(st->params.packetSizeBytes);
p->AddHeader(h);
p->AddPacketTag(TrafficKindTag(static_cast<uint8_t>(st->kind)));

int n = st->sock->SendTo(p, 0, dst);
if (n > 0)
{
    std::string kindStr = (st->kind == TRAFFIC_VOICE ? "voice" : (st->kind == TRAFFIC_VIDEO ? "video" : "web"));
  std::cout << "SEND,"
            << "time=" << Simulator::Now().GetSeconds() << ","
            << "src=" << st->selfAddr << ","
            << "dst=" << dstIp << ","
            << "seq=" << (st->seq - 1) << ","
            << "size=" << n << ","
            << "kind=" << kindStr
            << std::endl;
}

  // Schedule next packet during ON
  double gap = st->pktGapRv->GetValue();
  if (gap < 0.0005) gap = 0.0005;
  Simulator::Schedule(Seconds(gap), &UdpSendOne, st);
}

static void
UdpOnStateStep(Ptr<UdpFlowState> st)
{
  if (Simulator::Now() >= st->stopTime) return;

  // ---- Choose content kind for THIS ON burst ----
  double r = static_cast<double>(std::rand()) / RAND_MAX;
  if (r < st->pVoice)
    st->kind = TRAFFIC_VOICE;
  else
    st->kind = TRAFFIC_VIDEO;

  // Refresh params for the chosen kind
  st->params = GetParamsForKind(st->kind);

  // Recreate RVs that depend on the kind’s parameters
  st->onRv  = MakeExp(st->params.meanOnSec);
  st->offRv = MakeExp(st->params.meanOffSec);

  Ptr<UniformRandomVariable> gap = CreateObject<UniformRandomVariable>();
  double base = st->params.udpPktIntervalSec;
  gap->SetAttribute("Min", DoubleValue(std::max(0.0005, base * 0.7)));
  gap->SetAttribute("Max", DoubleValue(base * 1.3));
  st->pktGapRv = gap;

  // ---- Start ON period ----
  st->isOn = true;

  double onSec = st->onRv->GetValue();
  if (onSec < 0.01) onSec = 0.01;

  // Start sending immediately (self-reschedules)
  UdpSendOne(st);

  // After ON, go OFF
  Simulator::Schedule(Seconds(onSec), &UdpOffStateStep, st);
}


// // Randomly choose a traffic kind for a client
// static TrafficKind
// RandomTrafficKind()
// {
//   double r = static_cast<double>(rand()) / RAND_MAX;

//   // Example: 40% web, 25% video, 35% voice
//   if (r < 0.40)          return TRAFFIC_WEB;
//   else if (r < 0.65)     return TRAFFIC_VOICE;
//   else                   return TRAFFIC_VIDEO;
// }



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

  // Prefer per-packet tag (accurate for UDP)
  TrafficKindTag kt;
  Ptr<Packet> pcopy = item->GetPacket()->Copy();
  if (pcopy->PeekPacketTag(kt))
    {
      kindStr = KindToString(kt.GetKind());
    }
  else
    {
      // fallback: per-client label (useful for TCP)
      auto it = g_kindByIp.find(src.Get());
      if (it != g_kindByIp.end())
        {
          kindStr = KindToString(static_cast<uint8_t>(it->second));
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


static __attribute__((unused)) void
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



class WebSessionTcpApp : public Application
{
public:
  WebSessionTcpApp() = default;

  void Setup(Ptr<Node> node,
             Ipv4Address selfAddr,
             uint8_t ipTos,
             uint16_t tierPort,
             Time stopTime,
             uint32_t meanObjectBytes,
             double meanThinkSec)
  {
    m_node = node;
    m_selfAddr = selfAddr;
    m_ipTos = ipTos;
    m_port = tierPort;
    m_stopTime = stopTime;
    m_meanObjectBytes = meanObjectBytes;
    m_thinkRv = MakeExp(meanThinkSec);


    // Heavy-tail object size using Pareto around mean
    // mean = alpha*xm/(alpha-1) => xm = mean*(alpha-1)/alpha
    double alpha = 1.5;
    double xm = static_cast<double>(meanObjectBytes) * (alpha - 1.0) / alpha;
    m_objRv = CreateObject<ParetoRandomVariable>();
    m_objRv->SetAttribute("Scale", DoubleValue(xm));
    m_objRv->SetAttribute("Shape", DoubleValue(alpha));
    m_objRv->SetAttribute("Bound", DoubleValue(10.0 * meanObjectBytes));
  }

private:
  void StartApplication() override
  {
    m_socket = Socket::CreateSocket(m_node, TcpSocketFactory::GetTypeId());
    m_socket->SetIpTos(m_ipTos);

    // Start first session after small random delay (we will schedule externally too)
    ScheduleNextSession(Seconds(0.0));
  }

  void StopApplication() override
  {
    if (!m_sendEvent.IsExpired())    Simulator::Cancel(m_sendEvent);
    if (!m_sessionEvent.IsExpired()) Simulator::Cancel(m_sessionEvent);
    if (m_socket) m_socket->Close();
  }

  void ScheduleNextSession(Time delay)
  {
    if (Simulator::Now() + delay >= m_stopTime) return;
    m_sessionEvent = Simulator::Schedule(delay, &WebSessionTcpApp::BeginSession, this);
  }

  void BeginSession()
  {

    m_sessionId = g_nextWebSessionId++;
    //m_sentHdr = false;




    if (Simulator::Now() >= m_stopTime) return;

    // Pick destination from your pools (mostly DCs)
    double r = static_cast<double>(std::rand()) / RAND_MAX;
    std::vector<Ipv4Address> const *pool = nullptr;
    if (r < 0.85 && !g_dcAddrs.empty()) pool = &g_dcAddrs;
    else if (r < 0.95 && !g_ispAddrs.empty()) pool = &g_ispAddrs;
    else pool = &g_clientAddrs;

    Ipv4Address dstIp = Ipv4Address("0.0.0.0");
    if (pool && !pool->empty())
      {
        uint32_t idx = std::rand() % pool->size();
        dstIp = (*pool)[idx];
        if (pool == &g_clientAddrs && dstIp == m_selfAddr && pool->size() > 1)
          {
            dstIp = (*pool)[(idx + 1) % pool->size()];
          }
      }

      m_dstIp = dstIp;   // <-- ADD THIS

    InetSocketAddress remote(dstIp, m_port);


    // Close any previous connection and connect anew
    if (m_socket) m_socket->Close();
    m_socket = Socket::CreateSocket(m_node, TcpSocketFactory::GetTypeId());
    m_socket->SetIpTos(m_ipTos);
    m_socket->Connect(remote);

    // Draw an object size (bytes) to send this session
    m_bytesLeft = static_cast<uint32_t>(std::max(1.0, m_objRv->GetValue()));

    // Build session header bytes once; we will send it robustly across partial sends
    WebHdr hdr;
    hdr.magic = WEB_MAGIC;
    hdr.sessionId = m_sessionId;
    hdr.totalBytes = m_bytesLeft; // payload bytes (not counting header)

    std::memcpy(m_hdrBytes.data(), &hdr, sizeof(WebHdr));
    m_hdrOff = 0;




        std::cout << "TCP_START,"
              << "time=" << Simulator::Now().GetSeconds() << ","
              << "src=" << m_selfAddr << ","
              << "dst=" << m_dstIp << ","
              << "session=" << m_sessionId << ","
              << "bytes=" << m_bytesLeft
              << std::endl;

    // Start pumping bytes
    SendChunk();

    // After finishing, we'll schedule the think time
  }

void SendChunk()
{

  // --- Send header robustly (handle partial Send()) ---
  if (m_hdrOff < sizeof(WebHdr))
    {
      uint32_t remaining = sizeof(WebHdr) - m_hdrOff;

      // send only what is remaining
      Ptr<Packet> hp = Create<Packet>(m_hdrBytes.data() + m_hdrOff, remaining);
      int hs = m_socket->Send(hp);

      if (hs > 0)
        {
          m_hdrOff += static_cast<uint32_t>(hs);
        }

      // not done with header yet (or socket not ready)
      if (m_hdrOff < sizeof(WebHdr))
        {
          m_sendEvent = Simulator::Schedule(MilliSeconds(1), &WebSessionTcpApp::SendChunk, this);
          return;
        }
    }









  if (Simulator::Now() >= m_stopTime) return;

  const uint32_t chunk = 1400;
  uint32_t toSend = std::min(chunk, m_bytesLeft);

  Ptr<Packet> p = Create<Packet>(toSend);

  int sent = m_socket->Send(p);

  if (sent > 0)
  {
    // log what actually got accepted by the TCP socket
  std::cout << "SEND_TCP,"
            << "time=" << Simulator::Now().GetSeconds() << ","
            << "src=" << m_selfAddr << ","
            << "dst=" << m_dstIp << ","
            << "session=" << m_sessionId << ","
            << "size=" << sent << ","
            << "kind=web"
            << std::endl;

    m_bytesLeft -= static_cast<uint32_t>(sent);

    if (m_bytesLeft == 0)
    {
      double think = m_thinkRv->GetValue();
      if (think < 0.01) think = 0.01;
      ScheduleNextSession(Seconds(think));
      return;
    }

    // keep pushing quickly
    m_sendEvent = Simulator::Schedule(MilliSeconds(1), &WebSessionTcpApp::SendChunk, this);
    return;
  }

  // sent <= 0: socket not ready; retry soon (don't log, don't decrement)
  m_sendEvent = Simulator::Schedule(MilliSeconds(1), &WebSessionTcpApp::SendChunk, this);
}

private:
  Ptr<Node> m_node;
  Ptr<Socket> m_socket;
  Ipv4Address m_selfAddr;
  Ipv4Address m_dstIp; 

  uint8_t m_ipTos = 0;
  uint16_t m_port = 0;
  Time m_stopTime;

  uint32_t m_meanObjectBytes = 0;
  uint32_t m_bytesLeft = 0;

  Ptr<RandomVariableStream> m_thinkRv;
  Ptr<ParetoRandomVariable> m_objRv;

  EventId m_sendEvent;
  EventId m_sessionEvent;

  uint32_t m_sessionId = 0;

  // Robust header sending (handle partial Send())
  std::array<uint8_t, sizeof(WebHdr)> m_hdrBytes{};
  uint32_t m_hdrOff = 0;  // bytes already sent of header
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
  float mid_percent   = 0.33;
  float basic_percent = 0.33;  // more low-tier users
  bool usePrio = true;

  double pWeb   = 0.40;
  double pVoice = 0.35;
  double pVideo = 0.25;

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

cmd.AddValue("pWeb",   "Probability a client uses TCP web app", pWeb);
cmd.AddValue("pVoice", "Probability (within UDP bursts) of choosing voice", pVoice);
cmd.AddValue("pVideo", "Probability (within UDP bursts) of choosing video", pVideo);
cmd.Parse(argc, argv);

if (mid_percent < 0) mid_percent = 0;
if (basic_percent < 0) basic_percent = 0;
if (mid_percent + basic_percent > 1.0f)
  {
    float total = mid_percent + basic_percent;
    mid_percent   /= total;
    basic_percent /= total;
  }

  // Normalize content probabilities (avoid user typos)
double sum = pWeb + pVoice + pVideo;
if (sum <= 0.0) { pWeb = 0.40; pVoice = 0.35; pVideo = 0.25; sum = 1.0; }
pWeb   /= sum;
pVoice /= sum;
pVideo /= sum;

// Keep UDP choice normalized inside UDP world
double udpSum = pVoice + pVideo;
if (udpSum <= 0.0) { pVoice = 0.5; pVideo = 0.5; udpSum = 1.0; }
pVoice /= udpSum;
pVideo /= udpSum;

std::cout << "Content mix: pWeb=" << pWeb
          << ", pVoice=" << pVoice
          << ", pVideo=" << pVideo << std::endl;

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




  auto InstallWebServer = [&](Ptr<Node> n)
{
  auto add = [&](uint16_t port)
  {
    Ptr<WebTcpServerApp> s = CreateObject<WebTcpServerApp>();
    s->Setup(port);
    n->AddApplication(s);
    s->SetStartTime(Seconds(0.5));
    s->SetStopTime(Seconds(30.0));
  };

  add(premiumPort);
  add(midPort);
  add(basicPort);
};

  ApplicationContainer udpSinkApps;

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

                  if (c == 0)      q->SetAttribute("MaxSize", QueueSizeValue(QueueSize("15p")));
                  else if (c == 1) q->SetAttribute("MaxSize", QueueSizeValue(QueueSize("15p")));
                  else if (c == 2) q->SetAttribute("MaxSize", QueueSizeValue(QueueSize("20p")));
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

            udpSinkApps.Add(premiumSink.Install(cli));
            udpSinkApps.Add(midSink.Install(cli));
            udpSinkApps.Add(basicSink.Install(cli));

            InstallWebServer(cli);
            }
        }
    }

    NodeContainer all;
all.Add(dcs);
for (auto &g : ispGroups) all.Add(g);
for (auto &row : clients)
  for (auto &g : row) all.Add(g);

MobilityHelper mob;
mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
mob.Install(all);

  // ------------ Routing ------------
  Ipv4GlobalRoutingHelper::PopulateRoutingTables();

  // ------------ NetAnim + layout ------------
  AnimationInterface anim("dc_triangle.xml");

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

      udpSinkApps.Add(premiumSink.Install(dcs.Get(i)));
      udpSinkApps.Add(midSink.Install(dcs.Get(i)));
      udpSinkApps.Add(basicSink.Install(dcs.Get(i)));

      InstallWebServer(dcs.Get(i));

      anim.UpdateNodeDescription(dcs.Get(i),
          ("DC-" + std::to_string(i)).c_str());
      anim.SetConstantPosition(dcs.Get(i), baseX, DC_Y);

      for (int j = 0; j < ISP_Count; ++j)
        {

          double frac = (j + 1.0) / (ISP_Count + 1.0);
          double xISP = baseX - (DC_SPREAD * 0.5) + frac * DC_SPREAD;

          Ptr<Node> isp = ispGroups[i].Get(j);
          InstallWebServer(isp);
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

udpSinkApps.Start(Seconds(0.5));
udpSinkApps.Stop(Seconds(30.0));


  // re-populate routing (safe but redundant)
  Ipv4GlobalRoutingHelper::PopulateRoutingTables();
  DumpClientTierMap(premiumClients, midClients, basicClients);

  // pick a real address on the last DC as the “server”
  Ipv4Address serverAddr = GetFirstGlobalAddress(dcs.Get(DC_Count - 1));
  NS_ASSERT_MSG(serverAddr != Ipv4Address::GetAny(),
                "No global address on server DC");



Time startTime = Seconds(1.0);
Time stopTime  = Seconds(30.0);

// Start time spread (make this larger to get more realistic ramp-up)
Ptr<UniformRandomVariable> startRv = CreateObject<UniformRandomVariable>();
startRv->SetAttribute("Min", DoubleValue(0.0));
startRv->SetAttribute("Max", DoubleValue(5.0));  // up to 5s randomized start

auto installForTier = [&](const std::vector<Ptr<Node>>& tierClients,
                          uint8_t tosByte,
                          uint16_t tierPort)
{
for (auto cli : tierClients)
{
  Ipv4Address selfAddr;
  if (!GetPrimaryGlobalIpv4(cli, selfAddr))
  {
    continue;
  }

  // Decide whether this client is a TCP web client or a UDP (voice/video switching) client
  double rc = static_cast<double>(rand()) / RAND_MAX;
  bool isWebClient = (rc < pWeb);

  double startDelay = startRv->GetValue();

  if (!isWebClient)
  {
    Ptr<Socket> sock = Socket::CreateSocket(cli, UdpSocketFactory::GetTypeId());
    sock->SetIpTos(tosByte);

    Ptr<UdpFlowState> st = Create<UdpFlowState>();
    st->sock = sock;
    st->selfAddr = selfAddr;
    st->tierPort = tierPort;
    st->stopTime = stopTime;

    st->kind = TRAFFIC_VOICE;
    st->params = GetParamsForKind(st->kind);

    st->onRv  = MakeExp(st->params.meanOnSec);
    st->offRv = MakeExp(st->params.meanOffSec);

    st->pVoice = pVoice;
    st->pVideo = pVideo;

    Simulator::Schedule(startTime + Seconds(startDelay), &UdpOnStateStep, st);

    g_kindByIp[selfAddr.Get()] = TRAFFIC_VOICE; // optional
  }
  else
  {
    Ptr<WebSessionTcpApp> app = CreateObject<WebSessionTcpApp>();
    TrafficParams webParams = GetParamsForKind(TRAFFIC_WEB);

    app->Setup(cli,
               selfAddr,
               tosByte,
               tierPort,
               stopTime,
               webParams.meanObjectBytes,
               webParams.meanOffSec);

    cli->AddApplication(app);

    app->SetStartTime(startTime + Seconds(startDelay));
    app->SetStopTime(stopTime);

    g_kindByIp[selfAddr.Get()] = TRAFFIC_WEB;
  }
}
};

// Apply to tiers (your ToS bytes stay the same)
installForTier(premiumClients, 0x00, premiumPort);
installForTier(midClients,     0x20, midPort);
installForTier(basicClients,   0x40, basicPort);






  anim.SetBackgroundImage(
      "/Users/jaden/projects/Networks/ns-3.46/scratch/white.jpg",
      0, 0, 1.0, 1.0, 1.0);
  anim.EnablePacketMetadata(true);

  // Connect Rx trace to all PacketSink apps
    for (uint32_t i = 0; i < udpSinkApps.GetN(); ++i)
    {
      Ptr<PacketSink> sink = DynamicCast<PacketSink>(udpSinkApps.Get(i));
      if (sink)
      {
        sink->TraceConnectWithoutContext("Rx", MakeCallback(&UdpRxTracerWithDelay));
      }
    }

  // re-populate routing (safe but redundant)
  Ipv4GlobalRoutingHelper::PopulateRoutingTables();
  DumpClientTierMap(premiumClients, midClients, basicClients);



  FlowMonitorHelper flowmonHelper;
  Ptr<FlowMonitor> monitor = flowmonHelper.InstallAll();




  Simulator::Stop(Seconds(30.0));
  Simulator::Run();

  monitor->CheckForLostPackets();
  monitor->SerializeToXmlFile("flowmon.xml", true, true);
  std::cout << "Wrote FlowMonitor stats to flowmon.xml\n";


//   auto percentile = [](std::vector<double>& v, double p) -> double {
//   if (v.empty()) return 0.0;
//   std::sort(v.begin(), v.end());
//   double idx = p * (v.size() - 1);
//   size_t i = static_cast<size_t>(idx);
//   size_t j = std::min(i + 1, v.size() - 1);
//   double frac = idx - i;
//   return v[i] * (1.0 - frac) + v[j] * frac;
// };

// for (auto &kv : g_udpDelaysBySrc)
// {
//   auto &delays = kv.second;
//   if (delays.size() < 20) continue; // skip tiny samples
//   double p95 = percentile(delays, 0.95);
//   double p99 = percentile(delays, 0.99);
//   std::cout << "UDP_DELAY_STATS,src=" << Ipv4Address(kv.first)
//             << ",n=" << delays.size()
//             << ",p95=" << p95
//             << ",p99=" << p99
//             << std::endl;
// }

  Simulator::Destroy();

  return 0;
} 