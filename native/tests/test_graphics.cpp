#include "test_harness.h"
#include <QSet>
#include "ui/graphics.h"

using namespace uni::ui;

TEST(graphics_nvidia_display_adapter_prefers_opengl) {
    CHECK(windowsDisplayPrefersOpengl(QStringLiteral("PCI\\VEN_10DE&DEV_2507&SUBSYS_887C1043&REV_A1")));
    CHECK(windowsDisplayPrefersOpengl(QStringLiteral("pci\\ven_10de&dev_2507")));
}

TEST(graphics_other_vendors_keep_direct3d) {
    CHECK(!windowsDisplayPrefersOpengl(QStringLiteral("PCI\\VEN_8086&DEV_A7A8&SUBSYS_171E1025&REV_04")));
    CHECK(!windowsDisplayPrefersOpengl(QStringLiteral("PCI\\VEN_1002&DEV_73BF")));
    CHECK(!windowsDisplayPrefersOpengl(QString()));
}

TEST(graphics_chain_priority) {
    const QString nv = QStringLiteral("PCI\\VEN_10DE&DEV_2507");
    const QString intel = QStringLiteral("PCI\\VEN_8086&DEV_A7A8");
    auto head = [](const QStringList& l, int n) { return l.mid(0, n); };
    CHECK(head(buildChain("auto", "win32", nv).chain, 2) == (QStringList{"opengl", "d3d11"}));
    CHECK(buildChain("auto", "win32", intel).chain.first() == "d3d11");
    CHECK(head(buildChain("vulkan", "win32", nv).chain, 3) == (QStringList{"vulkan", "opengl", "d3d11"}));
    CHECK(head(buildChain("d3d11", "win32", nv).chain, 2) == (QStringList{"d3d11", "opengl"}));
    CHECK(buildChain("auto", "linux").chain == (QStringList{"opengl", "vulkan", "software"}));
    CHECK(buildChain("software", "linux").chain == (QStringList{"software"}));
    for (const char* plat : {"win32", "linux"}) {
        const QStringList chain = buildChain("auto", plat, nv).chain;
        CHECK(chain.size() == QSet<QString>(chain.begin(), chain.end()).size());
        CHECK(chain.last() == "software");
    }
}
