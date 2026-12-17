#include <spdlog/spdlog.h>

#include <mutex>
#include <optional>
#include <string>

#include "alerts.hpp"
#include "command.hpp"
#include "common.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/net/timed_http_client.hpp"
#include "kestrel/strategy/runner.hpp"
#include "kestrel/trading/order_latency.hpp"

namespace kestrel::app {

namespace {

class RunCommand : public Command {
   public:
    explicit RunCommand(std::optional<std::string> strategy_name)
        : mName(std::move(strategy_name)) {}

    int Run(const config::Configuration& config) override {
        if (config.HasMultiStrategies() && mName.has_value()) {
            spdlog::error(
                "run: positional strategy '{}' cannot be combined with "
                "[[strategies]]",
                *mName);
            return 2;
        }
        if (!config.HasMultiStrategies() && (!mName || mName->empty())) {
            spdlog::error(
                "run: strategy name is required unless [[strategies]] is "
                "configured");
            return 2;
        }
        std::string run_label = mName.value_or("");
        if (config.HasMultiStrategies()) {
            run_label.clear();
            for (const auto& spec : config.GetStrategies()) {
                const std::string& label =
                    !spec.label.empty() ? spec.label : spec.strategy;
                run_label += (run_label.empty() ? "" : ",") + label;
            }
        }
        BlockStopSignals();
        IgnoreSigpipe();
        AlertSession alerts(config, run_label);
        // From here, so a second signal still forces an exit while the
        // alerts post what is left (Close, below). The first stops the
        // runner once there is one.
        Running running;
        StopSignalWatcher watcher([&running] {
            std::lock_guard lock(running.mutex);
            if (running.runner) {
                running.runner->Stop();
            }
        });
        const int code =
            RunStrategy(config, run_label, alerts, watcher, running);
        alerts.Close();
        return code;
    }

   private:
    // The runner a stop signal stops, while there is one: the mutex keeps it
    // from going while the watcher stops it.
    struct Running {
        std::mutex mutex;
        strategy::Runner* runner = nullptr;
    };

    // Everything but the alerts' last posts; the runner is gone on return.
    int RunStrategy(const config::Configuration& config,
                    const std::string& run_label, AlertSession& alerts,
                    const StopSignalWatcher& watcher, Running& running) {
        CheckDatabaseDisk(config);
        LiveRunLock run_lock;
        std::unique_ptr<strategy::Runner> runner;
        if (config.HasMultiStrategies()) {
            auto session = BuildConfiguredSession(config);
            if (!session) {
                spdlog::error("run: {}", session.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            if (auto ok = ValidateForRun(config, *session); !ok) {
                spdlog::error("run: {}", ok.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            auto locked =
                AcquireLiveRunLock(run_label, config, session->symbols);
            if (!locked) {
                spdlog::error("run: {}", locked.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            run_lock = std::move(*locked);
            auto built = CreateRunner(config, std::move(*session));
            if (!built) {
                spdlog::error("run: {}", built.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            runner = std::move(*built);
        } else {
            const std::string& name = *mName;
            auto limits = ResolveRiskLimits(name, config);
            if (!limits) {
                spdlog::error("run: risk: {}", limits.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            if (auto ok = ValidateForRun(config, *limits); !ok) {
                spdlog::error("run: {}", ok.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            auto strategy = CreateStrategy(name, config);
            if (!strategy) {
                spdlog::error("run: strategy: {}",
                              strategy.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            auto locked = AcquireLiveRunLock(name, config,
                                             (*strategy)->Needs().symbols);
            if (!locked) {
                spdlog::error("run: {}", locked.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            run_lock = std::move(*locked);
            auto built =
                CreateRunner(name, config, std::move(*strategy), *limits);
            if (!built) {
                spdlog::error("run: {}", built.error().ToString());
                alerts.Stopped("could not start");
                return 1;
            }
            runner = std::move(*built);
        }
        if (watcher.Stopping()) {
            alerts.Stopped("stopped early, on a signal");
            return 0;
        }
        if (auto loop = alerts.LoopCallback()) {
            runner->SetLoopCallback(std::move(loop), alerts.MaxIdleSleep());
        }
        spdlog::info("running {} mode={}", run_label,
                     config::ToString(config.GetMode()));
        alerts.Started("running " + run_label);
        if (!runner->RiskGate()) {
            spdlog::warn("no [risk] limits: the strategy trades unchecked");
        }
        {
            std::lock_guard lock(running.mutex);
            running.runner = runner.get();
        }
        // A signal just before the runner was published above: Stop() before
        // Run() ends the run as soon as it has begun.
        if (watcher.Stopping()) {
            runner->Stop();
        }
        auto ran = runner->Run();
        {
            std::lock_guard lock(running.mutex);
            running.runner = nullptr;  // before the runner goes
        }
        if (!ran) {
            spdlog::error("run: {}", ran.error().ToString());
            alerts.Stopped("stopped on an error");
            return 1;
        }
        spdlog::info("stopped");
        alerts.Stopped("stopped");
        net::LogLatency(net::HttpLatency().Summarize(false));
        trading::LogOrderLatency(runner->OrderLatencySummary());
        return 0;
    }

    std::optional<std::string> mName;
};

}  // namespace

void AddRunCommand(CLI::App& app, CommandSlot& slot) {
    auto* sub = AddSubcommand(
        app, "run",
        "Run the named strategy (ma_crossover, market_maker, breakout, "
        "momentum_rotation, mean_reversion, squeeze_breakout, noise_breakout "
        "or trend_ensemble) with [strategy], or all [[strategies]] slots when "
        "omitted, trading through the paper or live venue and the [risk] "
        "limits until Ctrl-C or SIGTERM. Live mode requires [risk]");
    auto name = std::make_shared<std::optional<std::string>>();
    sub->add_option("strategy", *name,
                    "Strategy name (omit when [[strategies]] is configured)");
    sub->callback(
        [&slot, name] { slot = std::make_unique<RunCommand>(*name); });
}

}  // namespace kestrel::app
