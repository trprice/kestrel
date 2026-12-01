#include "alerts.hpp"

#include <spdlog/spdlog.h>

#include <iostream>

#include "command.hpp"
#include "common.hpp"
#include "kestrel/net/http_client.hpp"
#include "kestrel/util/notice.hpp"

namespace kestrel::app {

namespace {

// Every credential the configuration holds, so none can reach Discord even
// if a log line quotes one.
std::vector<std::string> Credentials(const config::Configuration& config) {
    std::vector<std::string> secrets;
    if (const auto& database = config.GetDatabase()) {
        secrets.push_back(database->password);
    }
    if (const auto* kraken =
            dynamic_cast<const config::KrakenConfiguration*>(&config);
        kraken && kraken->Credentials()) {
        secrets.push_back(kraken->Credentials()->api_key);
        secrets.push_back(kraken->Credentials()->api_secret);
    }
    if (const auto* binance =
            dynamic_cast<const config::BinanceUSConfiguration*>(&config);
        binance && binance->Credentials()) {
        secrets.push_back(binance->Credentials()->api_key);
        secrets.push_back(binance->Credentials()->api_secret);
    }
    if (const auto* schwab =
            dynamic_cast<const config::SchwabConfiguration*>(&config);
        schwab && schwab->Credentials()) {
        secrets.push_back(schwab->Credentials()->app_key);
        secrets.push_back(schwab->Credentials()->app_secret);
    }
    if (const auto* schwab =
            dynamic_cast<const config::SchwabConfiguration*>(&config);
        schwab && schwab->AccountNumber().size() >= 6) {
        // Kestrel masks it in its own lines, but a Schwab error body quoted
        // in a log line can carry it. Shorter would mask ordinary numbers.
        secrets.push_back(schwab->AccountNumber());
    }
    if (const auto* databento =
            dynamic_cast<const config::DatabentoConfiguration*>(&config);
        databento && databento->Credentials()) {
        secrets.push_back(databento->Credentials()->api_key);
    }
    if (const auto& alerts = config.GetAlerts(); alerts.credentials) {
        secrets.push_back(alerts.credentials->heartbeat_ping_key);
    }
    return secrets;
}

class AlertCommand : public Command {
   public:
    AlertCommand(std::optional<std::string> message, bool heartbeat)
        : mMessage(std::move(message)), mHeartbeat(heartbeat) {}

    int Run(const config::Configuration& config) override {
        const auto& settings = config.GetAlerts();
        const bool send_discord = !mHeartbeat || mMessage.has_value();
        const std::string text =
            mMessage.value_or("test alert from kestrel_app");
        const bool has_discord =
            settings.credentials &&
            !settings.credentials->discord_webhook_url.empty();
        if (send_discord && !has_discord) {
            spdlog::error(
                "alert: no Discord webhook: set discord_webhook_url in the "
                "secrets file's [alerts], or "
                "KESTREL_ALERTS_DISCORD_WEBHOOK_URL");
            return 1;
        }
        if (mHeartbeat) {
            if (!settings.heartbeat_slug) {
                spdlog::error(
                    "alert: no heartbeat configured: set heartbeat_slug in "
                    "[alerts]");
                return 1;
            }
            if (!settings.credentials ||
                settings.credentials->heartbeat_ping_key.empty()) {
                spdlog::error(
                    "alert: no heartbeat ping key: set heartbeat_ping_key in "
                    "the secrets file's [alerts], or "
                    "KESTREL_ALERTS_HEARTBEAT_PING_KEY");
                return 1;
            }
        }
        auto alerter = MakeAlerter(config, "");
        if (!alerter) {
            return 1;
        }
        if (!settings.enabled) {
            spdlog::warn(
                "alert: [alerts] enabled = false, so commands send nothing; "
                "sending this test anyway");
        }
        if (send_discord) {
            if (auto sent = alerter->SendNow(text); !sent) {
                spdlog::error("alert: {}", sent.error().ToString());
                return 1;
            }
            std::cout << "sent\n";
        }
        if (mHeartbeat) {
            if (auto sent = alerter->SendHeartbeat(); !sent) {
                spdlog::error("alert: {}", sent.error().ToString());
                return 1;
            }
            std::cout << "heartbeat sent to "
                      << *settings.RedactedHeartbeatUrl() << '\n';
        }
        return 0;
    }

   private:
    std::optional<std::string> mMessage;
    bool mHeartbeat = false;
};

}  // namespace

std::unique_ptr<net::Alerter> MakeAlerter(const config::Configuration& config,
                                          std::string_view strategy) {
    const auto& alerts = config.GetAlerts();
    const std::string webhook =
        alerts.credentials ? alerts.credentials->discord_webhook_url : "";
    const auto heartbeat = alerts.HeartbeatUrl();
    if (webhook.empty() && !heartbeat) {
        return nullptr;
    }
    std::string what;
    if (!strategy.empty()) {
        what = std::string(strategy) + ", ";
    }
    what += std::string(config::ToString(config.GetMode())) + ", " +
            std::string(config::ToString(config.GetProvider()));
    net::AlerterOptions options;
    options.header =
        alerts.name.empty() ? what : alerts.name + " (" + what + ")";
    options.secrets = Credentials(config);
    if (heartbeat) {
        options.heartbeat_url = *heartbeat;
        options.heartbeat_interval = alerts.heartbeat_interval;
    }
    return std::make_unique<net::Alerter>(
        std::make_shared<net::CprHttpClient>(std::chrono::seconds(3)), webhook,
        std::move(options));
}

AlertSession::AlertSession(const config::Configuration& config,
                           std::string_view strategy) {
    const auto& alerts = config.GetAlerts();
    if (!alerts.enabled) {
        return;
    }
    mAlerter = MakeAlerter(config, strategy);
    if (!mAlerter) {
        return;
    }
    mHasDiscord =
        alerts.credentials && !alerts.credentials->discord_webhook_url.empty();
    mRedactedHeartbeat = alerts.RedactedHeartbeatUrl();
    mHasHeartbeat = mRedactedHeartbeat.has_value();
    mHeartbeatInterval = alerts.heartbeat_interval;
    if (mHasDiscord) {
        mLifecycle = alerts.lifecycle;
        auto sink = mAlerter->Sink();
        sink->set_level(spdlog::level::err);
        // Never removed: other threads may still log while the run stops, and
        // the sink drops what it gets once the Alerter has closed.
        spdlog::default_logger()->sinks().push_back(std::move(sink));
        util::SetNoticeHandler([alerter = mAlerter](std::string_view text) {
            alerter->Notify(text);
        });
        spdlog::info("alerts: error lines and notices go to Discord");
    }
}

AlertSession::~AlertSession() { Close(); }

void AlertSession::Close() {
    if (!mAlerter) {
        return;
    }
    if (mHasDiscord) {
        util::SetNoticeHandler({});
        if (!mStopped && mLifecycle) {
            mAlerter->Notify("stopped unexpectedly (see the log)");
        }
    }
    mAlerter->Close();
    mAlerter.reset();
}

void AlertSession::Started(std::string_view what) {
    if (mAlerter && mHasDiscord && mLifecycle) {
        mAlerter->Notify("started: " + std::string(what));
    }
}

void AlertSession::Stopped(std::string_view how) {
    mStopped = true;
    if (mAlerter && mHasDiscord && mLifecycle) {
        mAlerter->Notify(how);
    }
}

std::function<void()> AlertSession::LoopCallback() {
    if (!mAlerter || !mHasHeartbeat) {
        return {};
    }
    if (!mHeartbeatLogged && mRedactedHeartbeat) {
        mHeartbeatLogged = true;
        spdlog::info("alerts: heartbeat pings {} every {} ms",
                     *mRedactedHeartbeat, mHeartbeatInterval.count());
    }
    return [alerter = mAlerter] { alerter->NoteAlive(); };
}

std::chrono::milliseconds AlertSession::MaxIdleSleep(
    std::chrono::milliseconds cap) const noexcept {
    if (!mHasHeartbeat) {
        return cap;
    }
    const auto quarter =
        std::max(std::chrono::milliseconds(1), mHeartbeatInterval / 4);
    return std::min(cap, quarter);
}

void AddAlertCommand(CLI::App& app, CommandSlot& slot) {
    auto* sub = AddSubcommand(
        app, "alert",
        "Post a test message to the Discord webhook ([alerts] "
        "discord_webhook_url) or send one test ping to the heartbeat URL "
        "(--heartbeat), to check them before a run");
    auto message = std::make_shared<std::optional<std::string>>();
    auto heartbeat = std::make_shared<bool>(false);
    sub->add_option("message", *message, "What to post to Discord");
    sub->add_flag("--heartbeat", *heartbeat,
                  "Send a test ping to <heartbeat_base_url>/<ping_key>/"
                  "<heartbeat_slug>");
    sub->callback([&slot, message, heartbeat] {
        slot = std::make_unique<AlertCommand>(*message, *heartbeat);
    });
}

}  // namespace kestrel::app
