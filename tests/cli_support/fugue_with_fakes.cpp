// A test-only `fugue`: the real command line, with fake node types and kernels registered
// through cli::Hooks. The run path, queue, lock and worker (which re-runs this same
// binary) are the production code; only what the nodes are and do is fake. It is built
// for tests and never installed.
//
// Node types: every node.json under the folder $FUGUE_NODE_MANIFESTS names, which the
// tests write. A missing folder is an empty registry. One resource type is declared, as a pack
// would: fugue/test-lora, whose files are in each model folder's `loras/` (ComfyUI's name).
//
// Kernels (the matching manifests are written by the tests):
//   fugue/note   -> text "hello"
//   fugue/echo   -> its `text` input as `text`
//   fugue/hold   -> waits until the file named by $FUGUE_TEST_GATE exists (forever when it
//                   is unset), or the run is cancelled; then text "released"
//   fugue/boom   -> fails with node_failed
//   fugue/gen    -> a provider node (capability image.generate), never reached by a run
//   fugue/stage  -> a provider node of a helper's stage (capability latent.sample): its job, with its `text` input, goes to the host it is
//                   placed on, which a test runs (a fake paired helper); text "staged"
//   fugue/gpu-note -> text "hello"; its manifest declares needs.gpu, so a run that holds it is never in a lane

#include <QDirIterator>
#include <QFile>
#include <QJsonObject>
#include <QThread>

#include <cstdio>

#include "cli/args.h"
#include "cli/cli.h"
#include "cli/runs.h"
#include "engine/fugue_home.h"
#include "engine/json.h"
#include "engine/remote_helper_provider.h"
#include "engine/run_lane_choice.h"

using namespace fugue;

namespace {

class Fn : public NodeKernel {
public:
    explicit Fn(std::function<Result<Values>(const NodeContext &)> function) : m_function(std::move(function)) {}
    Result<Values> run(const NodeContext &context) override { return m_function(context); }

private:
    std::function<Result<Values>(const NodeContext &)> m_function;
};

class Gen : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = QStringLiteral("image.generate");
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &, const Selection &) override {
        return makeError(QStringLiteral("internal"), QStringLiteral("not used"));
    }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &) override {
        return makeError(QStringLiteral("internal"), QStringLiteral("not used"));
    }
};

// A node of a helper's stage: the job is sent to the host the node is placed on and its answer is a text.
class Stage : public ProviderKernel {
public:
    Requirement requirement(const NodeType &, const Values &) const override {
        Requirement requirement;
        requirement.capability = QStringLiteral("latent.sample");
        return requirement;
    }
    Result<JobRequest> request(const NodeContext &context, const Selection &) override {
        JobRequest request;
        request.capability = QStringLiteral("latent.sample");
        request.params = QJsonObject{{"node", context.node}, {"text", context.input("text").text()}};
        return request;
    }
    Result<Values> outputs(const NodeContext &, const Selection &, const JobResult &) override { return Values{{"text", "staged"}}; }
};

void addManifestFolder(Registry &registry, const QString &folder) {
    if (folder.isEmpty())
        return;
    QStringList files;
    QDirIterator it(folder, {"node.json"}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        files << it.next();
    files.sort();
    for (const QString &path : files) {
        const Result<QJsonObject> manifest = readJsonObject(path);
        const Errors errors = manifest ? registry.addManifest(manifest.value()) : manifest.errors();
        for (const Error &error : errors)
            std::fprintf(stderr, "%s: %s: %s\n", qPrintable(path), qPrintable(error.code), qPrintable(error.message));
    }
}

} // namespace

int main(int argc, char **argv) {
    // FUGUE_HOME, as the real main() reads it: the tests of projects run it in a root.
    if (QString homeError; !applyFugueHome(argc, argv, &homeError)) {
        std::fprintf(stderr, "fugue: %s\n", qPrintable(homeError));
        return 2;
    }
    cli::Hooks hooks;
    hooks.addNodeTypes = [](Registry &registry) {
        registry.add(DeclaredPortType{*PortType::parse("fugue/test-lora"), PortKind::Resource, "Test LoRA", {}, {"loras"}, {}});
        addManifestFolder(registry, qEnvironmentVariable("FUGUE_NODE_MANIFESTS"));
    };
    hooks.addKernels = [](Kernels &kernels) {
        kernels.add("fugue/note", std::make_shared<Fn>([](const NodeContext &) -> Result<Values> {
                        return Values{{"text", "hello"}};
                    }));
        kernels.add("fugue/echo", std::make_shared<Fn>([](const NodeContext &context) -> Result<Values> {
                        return Values{{"text", context.input("text").text()}};
                    }));
        kernels.add("fugue/hold", std::make_shared<Fn>([](const NodeContext &context) -> Result<Values> {
                        const QString gate = qEnvironmentVariable("FUGUE_TEST_GATE");
                        for (int i = 0; i < 1500; ++i) { // 30 s at most, so a failed test leaves nothing behind
                            if (context.cancelled())
                                return makeError(QStringLiteral("cancelled"), QStringLiteral("Cancelled."));
                            if (!gate.isEmpty() && QFile::exists(gate))
                                return Values{{"text", "released"}};
                            QThread::msleep(20);
                        }
                        return makeError(QStringLiteral("node_timeout"), QStringLiteral("The gate never opened."));
                    }));
        kernels.add("fugue/boom", std::make_shared<Fn>([](const NodeContext &) -> Result<Values> {
                        return makeError(QStringLiteral("node_failed"), QStringLiteral("It always fails."));
                    }));
        kernels.add("fugue/gen", std::make_shared<Gen>());
        kernels.add("fugue/stage", std::make_shared<Stage>());
        kernels.add("fugue/gpu-note", std::make_shared<Fn>([](const NodeContext &) -> Result<Values> { return Values{{"text", "hello"}}; }));
    };
    if (!cli::wantsCli(argc, argv))
        return 2;
    // FUGUE_TEST_WAIT_ANNOUNCE_MS=100: a run that waits for another says so after 100 ms (with nobody to name, after 500 ms), not 1 s and 5 s.
    if (const int announce = qEnvironmentVariableIntValue("FUGUE_TEST_WAIT_ANNOUNCE_MS"); announce > 0)
        cli::setRunWaitingTimingForTest(announce, announce * 5);
    // FUGUE_TEST_HOST_POLL_MS=50: a paired helper's jobs are asked about every 50 ms, not 500.
    if (const int poll = qEnvironmentVariableIntValue("FUGUE_TEST_HOST_POLL_MS"); poll > 0)
        RemoteHelperProvider::setTimingForTest(poll, poll);
    // FUGUE_TEST_FAKE_HOSTS_ARE_OTHER_MACHINES=1: a paired helper at an address of this computer is another machine (a test serves its fake host on
    // one of its own interfaces, which a run's lane would otherwise take for this machine).
    if (qEnvironmentVariableIntValue("FUGUE_TEST_FAKE_HOSTS_ARE_OTHER_MACHINES") == 1)
        setThisComputerForTest([](const QString &) { return false; });
    return cli::run(argc, argv, hooks);
}
