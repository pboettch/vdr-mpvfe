// SPDX-License-Identifier: GPL-2.0-or-later
//
// mpvfe: a VDR output plugin for remote frontends (vdr-mpvfe, vdr-sxfe),
// speaking the xineliboutput network protocol with extensions that move
// the position and the read-ahead decisions to the server
// (docs/server-plugin.md).

#include "device.h"
#include "osd.h"
#include "server.h"

#include <vdr/plugin.h>

#include <arpa/inet.h>
#include <getopt.h>

#include <cstdlib>
#include <cstring>
#include <memory>

static const char *VERSION = MPVFE_VERSION;  // ../VERSION, see Makefile
static const char *DESCRIPTION = "Output device for remote frontends";

class cPluginMpvfe : public cPlugin {
public:
  const char *Version() override { return VERSION; }
  const char *Description() override { return DESCRIPTION; }
  const char *CommandLineHelp() override;
  bool ProcessArgs(int argc, char *argv[]) override;
  bool Initialize() override;
  bool Start() override;
  void Stop() override;
  const char **SVDRPHelpPages() override;
  cString SVDRPCommand(const char *Command, const char *Option, int &ReplyCode) override;

private:
  mpvfe::ServerConfig cfg_;
  int osd_w_ = 1280, osd_h_ = 720;
  bool primary_ = false;
  std::unique_ptr<mpvfe::cServer> server_;
  mpvfe::cMpvfeDevice *device_ = nullptr;  // owned by VDR
};

const char *cPluginMpvfe::CommandLineHelp()
{
  return "  -r [ADDR:]PORT, --remote=[ADDR:]PORT\n"
         "                       listen for clients on PORT (default 37890)\n"
         "  -o WxH, --osd=WxH    OSD size (default 1280x720)\n"
         "  -p MS, --pace=MS     read ahead at most MS of playing time for clients\n"
         "                       that report their position (default 3000, 0: off)\n"
         "  --primary            make this the primary device at startup\n"
         "  --clock-client=ADDR[,ADDR...]\n"
         "                       clients at these IPv4 addresses provide the replay\n"
         "                       position when connected (default: the first client\n"
         "                       that reports it)\n"
         "  --no-discovery       do not answer LAN discovery broadcasts\n"
         "  --allowed-hosts=FILE hosts allowed to connect (default:\n"
         "                       <config>/plugins/mpvfe/allowed_hosts.conf,\n"
         "                       else VDR's svdrphosts.conf)\n";
}

bool cPluginMpvfe::ProcessArgs(int argc, char *argv[])
{
  static const option opts[] = {
      {"remote", required_argument, nullptr, 'r'},
      {"osd", required_argument, nullptr, 'o'},
      {"pace", required_argument, nullptr, 'p'},
      {"primary", no_argument, nullptr, 'P'},
      {"no-discovery", no_argument, nullptr, 'D'},
      {"allowed-hosts", required_argument, nullptr, 'A'},
      {"clock-client", required_argument, nullptr, 'C'},
      // xineliboutput's options, so a command line can be switched over.
      {"local", required_argument, nullptr, 'l'},
      {nullptr, 0, nullptr, 0}};
  int c;
  while ((c = getopt_long(argc, argv, "r:o:p:", opts, nullptr)) != -1) {
    switch (c) {
    case 'r': {
      const char *colon = strrchr(optarg, ':');
      if (colon) {
        cfg_.bind_address.assign(optarg, colon - optarg);
        cfg_.port = atoi(colon + 1);
      } else {
        cfg_.port = atoi(optarg);
      }
      if (cfg_.port <= 0 || cfg_.port > 65535) {
        esyslog("mpvfe: invalid port in --remote=%s", optarg);
        return false;
      }
      break;
    }
    case 'o':
      if (sscanf(optarg, "%dx%d", &osd_w_, &osd_h_) != 2 || osd_w_ < 320 || osd_h_ < 240 ||
          osd_w_ > 4096 || osd_h_ > 4096) {
        esyslog("mpvfe: invalid --osd=%s", optarg);
        return false;
      }
      break;
    case 'p':
      cfg_.pace_ms = atoi(optarg);
      break;
    case 'P':
      primary_ = true;
      break;
    case 'D':
      cfg_.discovery = false;
      break;
    case 'A':
      cfg_.allowed_hosts = optarg;
      break;
    case 'C': {
      std::string list = optarg;
      size_t start = 0;
      while (start <= list.size()) {
        size_t end = list.find(',', start);
        if (end == std::string::npos)
          end = list.size();
        std::string a = list.substr(start, end - start);
        in_addr ia{};
        if (inet_pton(AF_INET, a.c_str(), &ia) != 1) {
          esyslog("mpvfe: invalid address '%s' in --clock-client", a.c_str());
          return false;
        }
        cfg_.clock_hosts.push_back(ia.s_addr);
        start = end + 1;
      }
      break;
    }
    case 'l':
      break;  // no local output in this plugin
    default:
      return false;
    }
  }
  return true;
}

bool cPluginMpvfe::Initialize()
{
  server_ = std::make_unique<mpvfe::cServer>(cfg_);
  device_ = new mpvfe::cMpvfeDevice(*server_, osd_w_, osd_h_);
  return true;
}

bool cPluginMpvfe::Start()
{
  server_->OnClientReady = [] { mpvfe::cMpvfeOsdProvider::RefreshAll(); };
  if (!server_->Listen())
    return false;
  if (primary_ && !device_->IsPrimaryDevice())
    cDevice::SetPrimaryDevice(device_->DeviceNumber() + 1);
  return true;
}

void cPluginMpvfe::Stop()
{
  if (server_)
    server_->Shutdown();
}

const char **cPluginMpvfe::SVDRPHelpPages()
{
  static const char *pages[] = {
      "STAT\n"
      "    Stream position, data dropped for slow clients, and the clients\n"
      "    with their queues and extensions.",
      nullptr};
  return pages;
}

cString cPluginMpvfe::SVDRPCommand(const char *Command, const char *Option, int &ReplyCode)
{
  if (!strcasecmp(Command, "STAT") && server_)
    return cString(server_->Stat().c_str());
  return nullptr;
}

VDRPLUGINCREATOR(cPluginMpvfe);
