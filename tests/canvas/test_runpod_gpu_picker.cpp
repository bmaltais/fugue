// The RunPod GPU picker's model (spec 8.12; settings/runpod_gpu_picker.h): search, the VRAM and price filters, the sorts, the ordered
// choice and Recommended, at the model seam with no window and no network.

#include <QtTest>

#include "settings/runpod_gpu_picker.h"

using fugue::RunPodGpu;
using fugue::RunPodGpuPicker;

namespace {

QList<RunPodGpu> catalog() {
    return {{"NVIDIA RTX A4000", "RTX A4000", 16, 0.25, "HIGH"},       {"NVIDIA GeForce RTX 3090", "RTX 3090", 24, 0.43, "NONE"},
            {"NVIDIA GeForce RTX 4090", "RTX 4090", 24, 0.69, "HIGH"}, {"NVIDIA RTX A6000", "RTX A6000", 48, 0.76, "MEDIUM"},
            {"NVIDIA L40S", "L40S", 48, 0.86, "LOW"},                  {"NVIDIA A100 80GB PCIe", "A100 PCIe", 80, 1.64, "LOW"},
            {"NVIDIA H100 80GB HBM3", "H100 SXM", 80, 2.99, "HIGH"},   {"NVIDIA L4", "L4", 24, 0, ""}};
}

QStringList shown(const RunPodGpuPicker &picker) {
    QStringList names;
    for (int row = 0; row < picker.rowCount(); ++row)
        names << picker.data(picker.index(row), RunPodGpuPicker::NameRole).toString();
    return names;
}

} // namespace

class TestRunPodGpuPicker : public QObject {
    Q_OBJECT

private slots:
    // The search is a case-insensitive piece of the name or the id: "a6" finds the RTX A6000, "4090" the RTX 4090, "hbm3" the H100 by its id.
    void searchMatchesThePieceOfANameOrAnId() {
        RunPodGpuPicker picker;
        picker.open(catalog(), {});
        QCOMPARE(picker.total(), 8);
        picker.setSearch("a6");
        QCOMPARE(shown(picker), QStringList{"RTX A6000"});
        picker.setSearch("4090");
        QCOMPARE(shown(picker), QStringList{"RTX 4090"});
        picker.setSearch("  HBM3 ");
        QCOMPARE(shown(picker), QStringList{"H100 SXM"});
        picker.setSearch("geforce"); // only in the ids
        QCOMPARE(shown(picker), (QStringList{"RTX 3090", "RTX 4090"}));
        picker.setSearch("xyz");
        QCOMPARE(picker.count(), 0);
        QVERIFY(RunPodGpuPicker::matches(catalog().at(0), ""));
    }

    // The filters combine with the search; a price ceiling leaves out a GPU with no price; open() clears them all.
    void filtersCombineWithTheSearch() {
        RunPodGpuPicker picker;
        picker.open(catalog(), {});
        picker.setMinMemoryGb(48);
        QCOMPARE(shown(picker), (QStringList{"RTX A6000", "L40S", "A100 PCIe", "H100 SXM"}));
        picker.setMaxPrice(1.0);
        QCOMPARE(shown(picker), (QStringList{"RTX A6000", "L40S"}));
        picker.setSearch("l4");
        QCOMPARE(shown(picker), QStringList{"L40S"});
        picker.setMinMemoryGb(0);
        QCOMPARE(shown(picker), QStringList{"L40S"}); // the L4 has no price: under a ceiling it is not shown
        picker.open(catalog(), {});
        QCOMPARE(picker.count(), 8);
        QCOMPARE(picker.search(), QString());
    }

    // Price sorts cheapest first with an unpriced GPU last; VRAM most first (price breaks a tie); name by name; availability most first.
    void sortsByPriceVramNameAndAvailability() {
        RunPodGpuPicker picker;
        picker.open(catalog(), {});
        QCOMPARE(shown(picker).first(), QString("RTX A4000"));
        QCOMPARE(shown(picker).last(), QString("L4"));
        picker.setSortKey("memory");
        QCOMPARE(shown(picker).mid(0, 3), (QStringList{"A100 PCIe", "H100 SXM", "RTX A6000"}));
        picker.setSortKey("name");
        QCOMPARE(shown(picker).first(), QString("A100 PCIe"));
        picker.setSortKey("availability");
        QCOMPARE(shown(picker).mid(0, 3), (QStringList{"RTX A4000", "RTX 4090", "H100 SXM"}));
        picker.setSortKey("nonsense");
        QCOMPARE(picker.sortKey(), QString("price"));
    }

    // The choice keeps its order: toggling adds at the end, a move reorders, a remove closes the gap, and each row knows its place.
    // A saved id the catalog no longer lists stays, with no price.
    void theChoiceIsAnOrderedList() {
        RunPodGpuPicker picker;
        picker.open(catalog(), {"NVIDIA GeForce RTX 4090", "Gone GPU"});
        QCOMPARE(picker.chosen().at(1).toMap().value("known").toBool(), false);
        picker.toggle("NVIDIA A100 80GB PCIe");
        QCOMPARE(picker.chosenIds(), (QStringList{"NVIDIA GeForce RTX 4090", "Gone GPU", "NVIDIA A100 80GB PCIe"}));
        picker.move(2, 0);
        QCOMPARE(picker.chosenIds().first(), QString("NVIDIA A100 80GB PCIe"));
        picker.remove("Gone GPU");
        QCOMPARE(picker.chosenIds(), (QStringList{"NVIDIA A100 80GB PCIe", "NVIDIA GeForce RTX 4090"}));
        picker.setSearch("4090");
        QCOMPARE(picker.data(picker.index(0), RunPodGpuPicker::PlaceRole).toInt(), 1);
        picker.toggle("NVIDIA GeForce RTX 4090");
        QCOMPARE(picker.data(picker.index(0), RunPodGpuPicker::PlaceRole).toInt(), -1);
        picker.toggle("not in the catalog"); // nothing to add
        QCOMPARE(picker.chosenIds(), QStringList{"NVIDIA A100 80GB PCIe"});
        picker.move(0, 5); // out of range: nothing
        QCOMPARE(picker.chosenIds(), QStringList{"NVIDIA A100 80GB PCIe"});
    }

    // Recommended: the cheapest available GPU with enough VRAM (the VRAM filter, else 24 GB) becomes the whole choice; the 3090 is
    // cheaper but gone.
    void recommendedPicksTheCheapestAvailableWithEnoughVram() {
        RunPodGpuPicker picker;
        picker.open(catalog(), {"NVIDIA L40S", "NVIDIA RTX A4000"});
        QVERIFY(picker.recommend());
        QCOMPARE(picker.chosenIds(), QStringList{"NVIDIA GeForce RTX 4090"});
        picker.setMinMemoryGb(80);
        QVERIFY(picker.recommend());
        QCOMPARE(picker.chosenIds(), QStringList{"NVIDIA A100 80GB PCIe"});
        QVERIFY(!picker.recommend(200)); // nothing that large: the choice stays
        QCOMPARE(picker.chosenIds(), QStringList{"NVIDIA A100 80GB PCIe"});
    }

    // The settings' line: the choice in order with VRAM, then the price range.
    void theSummaryNamesTheOrderAndThePriceRange() {
        QCOMPARE(RunPodGpuPicker::summary({"NVIDIA GeForce RTX 4090", "NVIDIA A100 80GB PCIe"}, catalog()),
                 QString("1. RTX 4090 24 GB · 2. A100 PCIe 80 GB · $0.69–$1.64 per hour"));
        QCOMPARE(RunPodGpuPicker::summary({"NVIDIA GeForce RTX 4090"}, catalog()), QString("1. RTX 4090 24 GB · $0.69 per hour"));
        QCOMPARE(RunPodGpuPicker::summary({"Gone GPU"}, catalog()), QString("1. Gone GPU"));
        QCOMPARE(RunPodGpuPicker::summary({}, catalog()), QString());
    }
};

QTEST_MAIN(TestRunPodGpuPicker)
#include "test_runpod_gpu_picker.moc"
