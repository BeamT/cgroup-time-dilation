/*
 * Copyright (c) 2026 The cgroup-time-dilation authors
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

/*
 * One Wi-Fi access point and a number of stations, each attached to a host tap
 * device, simulated in dilated real time.
 *
 * examples/wifi_echo.py creates the taps, connects a network namespace to each
 * station and drives this program. The taps must exist before it starts:
 * <prefix>-ap for the access point and <prefix>-sta0, <prefix>-sta1, ... for
 * the stations. Each host behind a station must use the MAC address
 * 02:00:00:00:00:<index + 1>.
 *
 * --neighbors adds stations on the same channel that each send 200 frames a
 * second to an access point of their own. They make the simulation expensive,
 * which is what dilation is for.
 */

#include "ns3/core-module.h"
#include "ns3/dilated-realtime-simulator-impl.h"
#include "ns3/dilation-progress.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/spectrum-module.h"
#include "ns3/tap-bridge-module.h"
#include "ns3/wifi-module.h"

#include <iostream>

using namespace ns3;

namespace
{

/*
 * In UseLocal mode TapBridge takes over the address of the first frame it reads
 * from the tap, whoever sent it, so set the station's address again shortly
 * after traffic starts. Only the device's address: the MAC's own copy also
 * resets the BSSID, which would undo the association.
 */
void
RestoreAddress(Ptr<WifiNetDevice> device, Mac48Address address)
{
    device->SetAddress(address);
}

} // namespace

int
main(int argc, char* argv[])
{
    std::string prefix = "td";
    uint32_t stations = 1;
    uint32_t neighbors = 0;
    double duration = 20.0;
    double factor = 1.0;
    std::string progressFile;
    std::string controlFile;

    CommandLine cmd(__FILE__);
    cmd.AddValue("prefix", "Name prefix of the tap devices", prefix);
    cmd.AddValue("stations", "Number of stations attached to a tap", stations);
    cmd.AddValue("neighbors", "Number of other stations sending on the same channel", neighbors);
    cmd.AddValue("duration", "Simulated seconds to run", duration);
    cmd.AddValue("factor", "Real seconds per simulated second", factor);
    cmd.AddValue("progress", "File to write progress records to", progressFile);
    cmd.AddValue("control", "File to read factor changes from", controlFile);
    cmd.Parse(argc, argv);

    // Real hosts check checksums, so they have to be computed.
    GlobalValue::Bind("ChecksumEnabled", BooleanValue(true));
    Config::SetDefault("ns3::DilatedRealtimeSimulatorImpl::DilationFactor", DoubleValue(factor));
    GlobalValue::Bind("SimulatorImplementationType",
                      StringValue("ns3::DilatedRealtimeSimulatorImpl"));

    NodeContainer ap(1);
    NodeContainer stas(stations);
    NodeContainer neighborAp(1);
    NodeContainer neighborStas(neighbors);

    auto channel = CreateObject<MultiModelSpectrumChannel>();
    channel->AddPropagationLossModel(CreateObject<LogDistancePropagationLossModel>());
    channel->SetPropagationDelayModel(CreateObject<ConstantSpeedPropagationDelayModel>());
    SpectrumWifiPhyHelper phy;
    phy.SetChannel(channel);
    phy.Set("ChannelSettings", StringValue("{6, 20, BAND_2_4GHZ, 0}"));

    WifiHelper wifi;
    wifi.SetStandard(WIFI_STANDARD_80211g);
    wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager",
                                 "DataMode",
                                 StringValue("ErpOfdmRate24Mbps"),
                                 "ControlMode",
                                 StringValue("ErpOfdmRate6Mbps"));

    const Ssid ssid("dilated");
    const Ssid neighborSsid("neighbor");
    WifiMacHelper mac;
    mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(ssid));
    NetDeviceContainer apDevice = wifi.Install(phy, mac, ap);
    mac.SetType("ns3::ApWifiMac", "Ssid", SsidValue(neighborSsid));
    NetDeviceContainer neighborApDevice = wifi.Install(phy, mac, neighborAp);
    mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid));
    NetDeviceContainer staDevices = wifi.Install(phy, mac, stas);
    mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(neighborSsid));
    NetDeviceContainer neighborDevices = wifi.Install(phy, mac, neighborStas);

    MobilityHelper mobility;
    auto positions = CreateObject<ListPositionAllocator>();
    positions->Add(Vector(0, 0, 0));
    for (uint32_t i = 0; i < stations; i++)
    {
        positions->Add(Vector(3, i, 0));
    }
    positions->Add(Vector(15, 0, 0));
    for (uint32_t i = 0; i < neighbors; i++)
    {
        positions->Add(Vector(18, i, 0));
    }
    mobility.SetPositionAllocator(positions);
    mobility.Install(NodeContainer(ap, stas, neighborAp, neighborStas));

    TapBridgeHelper tap;
    // An access point can relay frames for other addresses, so its tap can be
    // a port of an ordinary Linux bridge. A station cannot, and stands in for
    // the single host behind its tap.
    tap.SetAttribute("Mode", StringValue("UseBridge"));
    tap.SetAttribute("DeviceName", StringValue(prefix + "-ap"));
    tap.Install(ap.Get(0), apDevice.Get(0));
    tap.SetAttribute("Mode", StringValue("UseLocal"));
    for (uint32_t i = 0; i < stations; i++)
    {
        auto device = DynamicCast<WifiNetDevice>(staDevices.Get(i));
        uint8_t bytes[6] = {2, 0, 0, 0, 0, static_cast<uint8_t>(i + 1)};
        Mac48Address address;
        address.CopyFrom(bytes);
        // Association uses the frame exchange manager's copy of the address
        // and data frames use the device's, so both have to be set.
        device->SetAddress(address);
        device->GetMac()->GetFrameExchangeManager()->SetAddress(address);
        Simulator::Schedule(Seconds(2), &RestoreAddress, device, address);
        tap.SetAttribute("DeviceName", StringValue(prefix + "-sta" + std::to_string(i)));
        tap.Install(stas.Get(i), staDevices.Get(i));
    }

    PacketSocketHelper packetSocket;
    packetSocket.Install(NodeContainer(neighborAp, neighborStas));
    for (uint32_t i = 0; i < neighbors; i++)
    {
        PacketSocketAddress to;
        to.SetSingleDevice(neighborDevices.Get(i)->GetIfIndex());
        to.SetPhysicalAddress(neighborApDevice.Get(0)->GetAddress());
        to.SetProtocol(1);
        auto client = CreateObject<PacketSocketClient>();
        client->SetRemote(to);
        client->SetAttribute("PacketSize", UintegerValue(200));
        client->SetAttribute("MaxPackets", UintegerValue(0));
        client->SetAttribute("Interval", TimeValue(MilliSeconds(5)));
        neighborStas.Get(i)->AddApplication(client);
        client->SetStartTime(Seconds(1));
    }

    DilationProgress progress(progressFile, controlFile);
    progress.Start();
    Simulator::Stop(Seconds(duration));
    Simulator::Run();
    progress.Stop();

    auto* sim = DilatedRealtimeSimulatorImpl::Peek();
    const InjectionLedger led = sim->SnapshotLedger();
    std::cout << "simulated " << sim->GetSimElapsedS() << " s in " << sim->GetRealElapsedS()
              << " s, final factor " << sim->GetDilationFactor() << "; frames from the host: "
              << led.injected << " in, " << led.pending << " never delivered, worst skew "
              << led.skewMaxS << " s" << std::endl;
    Simulator::Destroy();
    return 0;
}
