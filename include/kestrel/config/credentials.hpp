#pragma once

#include <string>

namespace kestrel::config {

// Secrets never live in the main config file: they come from environment
// variables or a separate secrets file that is excluded from version control.
// Deliberately no stream/format operators, so they are hard to log by accident.

struct KrakenCredentials {
    std::string api_key;
    std::string api_secret;  // base64, as shown in Kraken's key management page
};

struct BinanceUSCredentials {
    std::string api_key;
    std::string api_secret;
};

struct SchwabCredentials {
    std::string app_key;     // OAuth client id
    std::string app_secret;  // OAuth client secret
};

struct DatabentoCredentials {
    std::string api_key;
};

// A Discord webhook URL holds its token in the path
// (https://discord.com/api/webhooks/<id>/<token>), and a Healthchecks ping
// key lets anyone ping or create checks in the project.
struct AlertCredentials {
    std::string discord_webhook_url;
    std::string heartbeat_ping_key;
    // Where `kestrel_app report --post` posts, apart from the error alerts
    // so the daily report does not bury them.
    std::string report_webhook_url;
};

}  // namespace kestrel::config
