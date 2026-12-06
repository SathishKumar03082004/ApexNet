#pragma once

#include "diagnostics.hpp"

#include <filesystem>
#include <vector>

namespace apexnet {

struct ClientDashboardRow {
    std::uint32_t player, room;
    std::string endpoint;
    const char* role;
    LinkMeasurements link;
    ByteRates rates;
    double send_target, snapshot_hz;
};

struct ServerDashboard {
    unsigned capacity = 0, tick_rate = 0, packet_threads = 0, active = 0;
    std::uint32_t tick = 0;
    double uptime = 0, actual_tick_rate = 0, work_ms = 0;
    TrafficTotals traffic;
    ByteRates rates;
    std::uint64_t rejected = 0, limited = 0, invalid_input = 0;
    std::vector<ClientDashboardRow> clients;
};

inline std::string escape_html(std::string_view value) {
    std::string result;
    for (const char ch : value) {
        switch (ch) {
        case '&': result += "&amp;"; break;
        case '<': result += "&lt;"; break;
        case '>': result += "&gt;"; break;
        case '"': result += "&quot;"; break;
        default: result.push_back(ch); break;
        }
    }
    return result;
}

inline void write_dashboard(const std::filesystem::path& path, const ServerDashboard& stats) {
    auto temporary = path;
    temporary += ".tmp";
    std::ofstream file(temporary, std::ios::trunc);
    if (!file)
        throw std::runtime_error("Cannot write ApexNet dashboard");
    file << R"HTML(<!doctype html><html lang="en"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="refresh" content="2"><title>ApexNet server</title>
<style>
:root{color-scheme:dark;background:#101721;color:#eff4fa;font:16px system-ui,sans-serif}
body{margin:0 auto;padding:2rem clamp(1rem,4vw,3rem);max-width:80rem}
h1{font-size:2rem;margin:0 0 .3rem}h2{font-size:1.2rem;margin:1.8rem 0 .65rem}
p,small{color:#adbdcf}.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(12rem,1fr));gap:.8rem}
.card{background:#1b2635;border:1px solid #314255;border-radius:.65rem;padding:.85rem 1rem}
.card span{display:block;font-size:1.35rem;font-weight:650;color:#8ae4d3;margin:.35rem 0}
.table{overflow:auto;border:1px solid #314255;border-radius:.65rem}
table{border-collapse:collapse;width:100%;text-align:left;font-variant-numeric:tabular-nums}
th,td{padding:.65rem .75rem;white-space:nowrap;border-bottom:1px solid #2b394a}
th{background:#243246;color:#d5e1ee}td{background:#182332}
</style><main><h1>ApexNet server</h1>)HTML";
    file << std::fixed << std::setprecision(1)
         << "<p>Tick " << stats.tick << " &middot; Uptime " << stats.uptime << " s &middot; "
         << stats.packet_threads << " packet threads</p><div class=\"cards\">";
    const auto card = [&](const char* label, double value, const char* unit) {
        file << "<div class=\"card\"><small>" << label << "</small><span>"
             << value << ' ' << unit << "</span></div>";
    };
    file << "<div class=\"card\"><small>Connected clients</small><span>" << stats.active << '/'
         << stats.capacity << "</span></div>";
    card("Simulation rate", stats.actual_tick_rate, "Hz");
    card("Tick work", stats.work_ms, "ms");
    card("Upload", stats.rates.upload / 1024, "KiB/s");
    card("Download", stats.rates.download / 1024, "KiB/s");
    file << "</div><p>Target " << stats.tick_rate << " Hz &middot; UDP datagrams "
         << stats.traffic.tx_packets << " sent / " << stats.traffic.rx_packets
         << " received &middot; Simulated drops " << stats.traffic.drops
         << "</p><p>Rejected " << stats.rejected << " &middot; Blocked or limited "
         << stats.limited << " &middot; Invalid input " << stats.invalid_input
         << "</p><h2>Connected clients</h2><div class=\"table\"><table><thead><tr>"
         << "<th>Player</th><th>Endpoint</th><th>Room</th><th>Role</th><th>Latest RTT</th>"
         << "<th>Smoothed RTT</th><th>Jitter</th><th>Loss</th><th>Upload</th><th>Download</th>"
         << "<th>Send target</th><th>Snapshots</th></tr></thead><tbody>";
    if (stats.clients.empty())
        file << "<tr><td colspan=\"12\">No connected clients</td></tr>";
    for (const auto& row : stats.clients) {
        file << "<tr><td>" << row.player << "</td><td>" << escape_html(row.endpoint)
             << "</td><td>" << row.room << "</td><td>" << row.role
             << "</td><td>" << row.link.latest_rtt_ms << " ms</td><td>"
             << row.link.smoothed_rtt_ms << " ms</td><td>" << row.link.jitter_ms
             << " ms</td><td>" << row.link.loss_percent() << " %</td><td>"
             << row.rates.upload / 1024 << " KiB/s</td><td>" << row.rates.download / 1024
             << " KiB/s</td><td>" << row.send_target / 1024 << " KiB/s</td><td>"
             << row.snapshot_hz << " Hz</td></tr>";
    }
    file << "</tbody></table></div><p>Client loss is estimated from acknowledged and expired "
         << "encrypted data batches. Jitter tracks variation in consecutive round trips.</p></main></html>";
    file.close();
    if (!file)
        throw std::runtime_error("Cannot finish writing ApexNet dashboard");
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    if (error)
        throw std::runtime_error("Cannot replace ApexNet dashboard file");
}

} // namespace apexnet
