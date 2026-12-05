#include <spdlog/spdlog.h>

#include <iostream>
#include <thread>

#include "alerts.hpp"
#include "command.hpp"
#include "common.hpp"
#include "kestrel/db/run_report.hpp"
#include "kestrel/net/alerts.hpp"
#include "kestrel/reporting/run_report.hpp"
#include "kestrel/util/retry.hpp"

namespace kestrel::app {

namespace {

// The daily P&L report: every recorded run still going, or ended in the last
// 24 hours, read from the [database] (see reporting::FormatRunReport),
// printed or, with --post, posted to the report webhook. Meant for a daily
// timer. It writes nothing, beyond the migrations every command that opens
// the database applies.
class ReportCommand : public Command {
   public:
    explicit ReportCommand(bool post) : mPost(post) {}

    int Run(const config::Configuration& config) override {
        const auto& alerts = config.GetAlerts();
        // It covers every run in the database, so the header names the
        // config's [alerts] name (say, the machine) rather than a strategy.
        const std::string header =
            alerts.name.empty() ? std::string("Daily P&L report")
                                : alerts.name + ": daily P&L report";
        bool post = mPost;
        if (post && !alerts.enabled) {
            spdlog::warn(
                "report: [alerts] enabled = false, so the report is printed, "
                "not posted");
            post = false;
        }
        std::unique_ptr<net::Alerter> alerter;
        if (post) {
            // Before the database, so a timer set up without the webhook
            // fails at once.
            alerter = MakeReportAlerter(config, header);
            if (!alerter) {
                spdlog::error(
                    "report: no report webhook: set report_webhook_url in the "
                    "secrets file's [alerts], or "
                    "KESTREL_ALERTS_REPORT_WEBHOOK_URL");
                return 1;
            }
        }
        auto database = OpenDatabase(config);
        if (!database) {
            spdlog::error("database: {}", database.error().ToString());
            return 1;
        }
        db::ReportOptions options;
        options.now = types::Now();
        auto runs = db::LoadReportedRuns(**database, options);
        if (!runs) {
            spdlog::error("database: {}", runs.error().ToString());
            return 1;
        }
        auto lines = reporting::FormatRunReport(*runs, options);
        // Masked as alerts are (equity and balances, tokens), so what is
        // printed is what would be posted; posting masks the credentials too.
        for (std::string& line : lines) {
            line = net::RedactAlert(line, {});
        }
        if (!post) {
            std::cout << header << '\n';
            for (const std::string& line : lines) {
                std::cout << line << '\n';
            }
            return 0;
        }
        return Post(*alerter, header, lines);
    }

   private:
    static int Post(net::Alerter& alerter, const std::string& header,
                    const std::vector<std::string>& lines) {
        const auto messages = reporting::SplitReport(
            lines, reporting::ReportMessageBudget(header));
        // Discord's 429s and outages are retried a few times: the report
        // comes once a day.
        util::RetryPolicy policy;
        policy.max_attempts = 4;
        policy.initial_delay = std::chrono::seconds(2);
        for (std::size_t i = 0; i < messages.size(); ++i) {
            if (i > 0) {
                // Well inside Discord's 5 posts in 2 s per webhook.
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            auto sent = util::Retry(
                policy, [&] { return alerter.SendNow(messages[i]); });
            if (!sent) {
                // The parts before it stay posted; a rerun posts them again.
                spdlog::error("report: message {} of {}: {}", i + 1,
                              messages.size(), sent.error().ToString());
                return 1;
            }
        }
        alerter.Close();
        std::cout << "posted the report in " << messages.size()
                  << (messages.size() == 1 ? " message\n" : " messages\n");
        return 0;
    }

    bool mPost;
};

}  // namespace

void AddReportCommand(CLI::App& app, CommandSlot& slot) {
    auto* sub = AddSubcommand(
        app, "report",
        "The daily P&L report from the [database]: a line per recorded run "
        "still going or ended in the last 24 hours, and stale runs flagged; "
        "printed, or posted to the report webhook with --post");
    auto post = std::make_shared<bool>(false);
    sub->add_flag("--post", *post,
                  "Post it to [alerts] report_webhook_url (from the secrets "
                  "file) instead of printing it");
    sub->callback([&slot, post] {
        slot = std::make_unique<ReportCommand>(*post);
    });
}

}  // namespace kestrel::app
