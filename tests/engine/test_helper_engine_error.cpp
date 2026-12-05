// The engine's reason for a component that cannot load (helper/src/engine_error.h, #542): the helper
// appends the last error line of the engine's log to the generic message, so a missing tokenizer is
// not shown as "cannot load component" alone.

#include <QtTest>

#include <string>

#include "../../helper/src/engine_error.h"

using namespace fugue_helper;

class TestHelperEngineError : public QObject {
    Q_OBJECT

private slots:
    void aLogLineIsReducedToItsReason() {
        QCOMPARE(engineLogReason("failed to build model runners: MOSS-Image requires a tokenizer --- component_builders.cpp:60\n"),
                 std::string("failed to build model runners: MOSS-Image requires a tokenizer"));
        QCOMPARE(engineLogReason("no suffix at all\r\n"), std::string("no suffix at all"));
        QVERIFY(engineLogReason("\n").empty());
    }

    void aGenericLoadFailureGetsTheEngineReason() {
        const std::string generic = "line 38, column 17: cannot load component from '/m/qwen.safetensors'";
        QCOMPARE(withEngineReason(generic, "MOSS-Image requires the official Qwen3.5 tokenizer.json"),
                 generic + " (the engine said: MOSS-Image requires the official Qwen3.5 tokenizer.json)");
    }

    // #950: a sample that failed said only "diffusion model compute failed"; the reason was in the log.
    void aFailedComputeGetsTheEngineReason() {
        const std::string reason = "Qwen Image 2.1: vision slots and reference latents must have matching sizes";
        for (const std::string &generic : {std::string("diffusion model compute failed"), std::string("prompt encoding failed")}) {
            EngineReason kept;
            kept.record(reason + " --- qwen_image_2_1.hpp:478\n");
            QCOMPARE(kept.explain(generic), generic + " (the engine said: " + reason + ")");
        }
    }

    void otherMessagesAndRepeatsAreLeftAlone() {
        QCOMPARE(withEngineReason("out of memory", "some earlier error"), std::string("out of memory"));
        QCOMPARE(withEngineReason("cannot load component from 'x'", ""), std::string("cannot load component from 'x'"));
        const std::string already = "cannot load component from 'x': tokenizer is missing";
        QCOMPARE(withEngineReason(already, "tokenizer is missing"), already);
    }

    void aReasonIsClearedWhenAnOperationStartsAndSpentWhenUsed() {
        EngineReason reason;
        const std::string generic = "cannot load component from 'x'";
        reason.record("an old upscaler error --- upscale.cpp:1\n");
        reason.reset(); // the next operation starts
        QCOMPARE(reason.explain(generic), generic);
        reason.record("tokenizer missing --- a.cpp:2\n");
        QCOMPARE(reason.explain(generic), generic + " (the engine said: tokenizer missing)");
        QCOMPARE(reason.explain(generic), generic); // spent
    }

    // #805: an upscale that ran out of GPU memory failed with "line 15, column 13: line 10, column 12: upscale failed".
    void programPositionsAreDroppedFromAMessage() {
        QCOMPARE(withoutProgramPositions("line 15, column 13: line 10, column 12: upscale failed"), std::string("upscale failed"));
        QCOMPARE(withoutProgramPositions("line 38, column 17: cannot load component from 'x'"), std::string("cannot load component from 'x'"));
        QCOMPARE(withoutProgramPositions("no positions here"), std::string("no positions here"));
        QCOMPARE(withoutProgramPositions("the file baseline 3 is missing, line 4"), std::string("the file baseline 3 is missing, line 4"));
        QCOMPARE(withoutProgramPositions("line x, column 2: kept"), std::string("line x, column 2: kept"));
    }

    void aMemoryShortageLineIsRecognisedEvenFromAWarning() {
        const std::string line = "execution engine cannot make enough memory available: not enough memory on CUDA0: need 1808.00 MB device"
                                 " / 1360.00 MB budget, available 625.13 MB device / unlimited budget --- execution_engine.cpp:1046\n";
        QVERIFY(isMemoryShortage(line));
        QVERIFY(isMemoryShortage("cudaMalloc failed: out of memory"));
        QVERIFY(!isMemoryShortage("upscaler compute failed"));
        EngineReason reason;
        reason.recordWarning("a harmless warning --- a.cpp:1\n");
        QVERIFY(reason.shortage().empty());
        reason.recordWarning(line);
        reason.record("upscaler compute failed --- image_upscale.cpp:124\n"); // the last error line does not hide it
        QVERIFY(reason.shortage().find("need 1808.00 MB device") != std::string::npos);
        QVERIFY(reason.shortage().find("---") == std::string::npos);
        reason.reset();
        QVERIFY(reason.shortage().empty());
    }

    void anUpscaleTriedAgainAfterOutOfMemoryUsesASmallerTile() {
        QCOMPARE(smallerUpscaleTile(512), int64_t(256));
        QCOMPARE(smallerUpscaleTile(0), int64_t(256)); // the engine's own 512
        QCOMPARE(smallerUpscaleTile(2048), int64_t(1024));
        QCOMPARE(smallerUpscaleTile(200), int64_t(96));
        QCOMPARE(smallerUpscaleTile(100), int64_t(64));
        QCOMPARE(smallerUpscaleTile(64), int64_t(64)); // no smaller one
        QCOMPARE(smallerUpscaleTile(32), int64_t(64)); // never under the least
    }

    void aLongReasonIsCutAndASettingLikeTokenizerPathIsRefused() {
        const std::string generic = "cannot load component from 'x'";
        const std::string text = withEngineReason(generic, std::string(5000, 'a'));
        QVERIFY2(text.size() < generic.size() + 300, "too long");
        QVERIFY(text.find("...") != std::string::npos);
        std::string wide = "a"; // so the cap falls inside a character
        for (int i = 0; i < 150; ++i)
            wide += "\xC3\xA9"; // two-byte characters: no cut inside one
        const std::string cut = cappedReason(wide);
        QVERIFY(!QString::fromStdString(cut).contains(QChar(QChar::ReplacementCharacter)));
        QVERIFY(tokenizerPathError("/models/tokenizers/q.json").empty());
        QVERIFY(!tokenizerPathError("/models/a=b/q.json").empty());
        QVERIFY(!tokenizerPathError("/models/a,b/q.json").empty());
    }
};

QTEST_GUILESS_MAIN(TestHelperEngineError)
#include "test_helper_engine_error.moc"
