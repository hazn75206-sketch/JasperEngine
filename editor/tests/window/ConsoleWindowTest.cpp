// (c) JasperDev and contributors
// SPDX-License-Identifier: MIT

#include "Out.h"
#include "Scene.h"
#include "window/ConsoleWindow.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>
#include <vector>

namespace ConsoleWindowTest_cpp {

using namespace jasperengine::editor;

// R36: clicking an events line selects the GameObject it names; ids repeat across additive scenes,
// so the name the line gives decides between them, and the played scene comes first
TEST(ConsoleWindow, EventLinesSelectTheGameObjectTheyName) {
    const auto objects = ConsoleWindow::eventObjects("Door (Front Door #12):opened -> Light (Lamp #40):setOn, Thing (#7)");
    ASSERT_EQ(objects.size(), 3u);
    EXPECT_EQ(objects[0].name, "Front Door");
    EXPECT_EQ(objects[0].entity, 12u);
    EXPECT_EQ(objects[1].name, "Lamp");
    EXPECT_EQ(objects[1].entity, 40u);
    EXPECT_EQ(objects[2].name, "");
    EXPECT_EQ(objects[2].entity, 7u);
    EXPECT_TRUE(ConsoleWindow::eventObjects("no #ids here, #x) or #3 alone").empty());

    jasperengine::Scene played;
    jasperengine::Scene additive;
    const jasperengine::Entity inPlayed = played.createEntity();
    played.setEntityName(inPlayed, "Lamp");
    jasperengine::Entity inAdditive = additive.createEntity();
    while (inAdditive < inPlayed) inAdditive = additive.createEntity();
    ASSERT_EQ(inAdditive, inPlayed) << "the same id in both scenes";
    additive.setEntityName(inAdditive, "Front Door");
    const std::vector<const jasperengine::EntityRegistry*> scenes{&played, &additive};

    ConsoleWindow::EventObject door;
    door.name = "Front Door";
    door.entity = static_cast<uint32_t>(inPlayed);
    EXPECT_EQ(ConsoleWindow::eventObjectScene(scenes, door), 1) << "the name picks the additive scene's";
    ConsoleWindow::EventObject lamp = door;
    lamp.name = "Lamp";
    EXPECT_EQ(ConsoleWindow::eventObjectScene(scenes, lamp), 0);
    ConsoleWindow::EventObject unnamed = door;
    unnamed.name.clear();
    EXPECT_EQ(ConsoleWindow::eventObjectScene(scenes, unnamed), 0) << "no name: the played scene first";
    ConsoleWindow::EventObject gone = door;
    gone.entity = 999999u;
    EXPECT_EQ(ConsoleWindow::eventObjectScene(scenes, gone), -1);
}

TEST(ConsoleWindow, SelectionFindsRetainedIdsAndSurvivesEviction) {
    if (!Out::memorySinkId()) Out::startLogging();
    Out::clearConsole();
    ConsoleWindow window;
    EXPECT_FALSE(window.hasSelectedMessage());
    EXPECT_FALSE(window.selectLog(0));

    std::vector<uint64_t> ids;
    for (int i = 0; i < 64; i++) {
        Out::build("selection record " + std::to_string(i));
        ids.push_back(Out::lastLogId());
    }
    for (size_t index : {size_t(0), size_t(31), size_t(63)}) {
        ASSERT_TRUE(window.selectLog(ids[index]));
        EXPECT_TRUE(window.hasSelectedMessage());
        const auto state = window.viewState(0);
        EXPECT_TRUE(state.hasSelection);
        EXPECT_EQ(state.selectedId, ids[index]);
    }
    EXPECT_FALSE(window.selectLog(std::numeric_limits<uint64_t>::max()));
    EXPECT_TRUE(window.hasSelectedMessage());

    ASSERT_TRUE(window.selectLog(ids.front()));
    Out::build(std::string(10000, '\n'));
    const uint64_t oversizedId = Out::lastLogId();
    EXPECT_FALSE(window.selectLog(ids.front()));
    EXPECT_FALSE(window.hasSelectedMessage());
    ASSERT_TRUE(window.selectLog(oversizedId));
    EXPECT_TRUE(window.hasSelectedMessage());
    window.clear();
    EXPECT_FALSE(window.hasSelectedMessage());
    EXPECT_FALSE(window.selectLog(oversizedId));
    Out::clearConsole();
}

TEST(ConsoleWindow, LogEntryExportIncludesCompleteDetails) {
    LogData log;
    log.type = LogType::Error;
    log.severity = ConsoleWindow::SEVERITY_ERROR_MESSAGE;
    log.level = LogLevel::Error;
    log.flags = 0;
    log.timeSeconds = 1735000000.125;
    log.id = 42;
    log.category = "lua";
    log.file = "engine/script/Lua.cpp";
    log.line = 77;
    log.frame = 9;
    log.threadName = "main";
    log.message = "boom\nsecond line";
    SourceLocation location;
    location.path = "scripts/player.lua";
    location.line = 12;
    location.column = 3;
    location.kind = "lua";
    log.locations.push_back(location);

    const std::string text = ConsoleWindow::formatLogEntry(log, 3);
    EXPECT_NE(text.find("[ERROR]"), std::string::npos) << text;
    EXPECT_NE(text.find("type=error level=error category=lua id=42"), std::string::npos) << text;
    EXPECT_NE(text.find("source=engine/script/Lua.cpp:77 frame=9 thread=main"), std::string::npos) << text;
    EXPECT_NE(text.find("    boom\n    second line\n"), std::string::npos) << text;
    EXPECT_NE(text.find("scripts/player.lua:12:3"), std::string::npos) << text;
    EXPECT_NE(text.find("occurrences: 3 (merged by Collapse)"), std::string::npos) << text;
}

TEST(ConsoleWindow, LogExportHeaderDescribesActiveFiltersAndCounts) {
    LogData warning;
    warning.type = LogType::Warning;
    warning.severity = ConsoleWindow::SEVERITY_WARNING;
    warning.level = LogLevel::Warn;
    warning.id = 1;
    warning.category = "editor";
    warning.message = "watch out";
    LogData error = warning;
    error.type = LogType::Error;
    error.severity = ConsoleWindow::SEVERITY_ERROR_MESSAGE;
    error.level = LogLevel::Error;
    error.id = 2;
    error.message = "broken";
    LogData info = warning;
    info.type = LogType::Info;
    info.severity = ConsoleWindow::SEVERITY_LOG;
    info.level = LogLevel::Info;
    info.id = 3;
    info.message = "fine";

    ConsoleExportFilters filters;
    filters.info = true;
    filters.warnings = false;
    filters.errors = true;
    filters.search = "build";
    filters.searchMatchCase = true;
    filters.hiddenCategories = {"audio", ""};
    filters.eventsOnly = true;
    filters.collapse = true;
    ConsoleExportMetadata metadata;
    metadata.generatedAt = "2026-12-24 03:20:01.123";
    metadata.editorVersion = "1.2.3";
    metadata.platform = "Android";
    metadata.projectName = "Game";
    metadata.projectPath = "/storage/Game";
    metadata.storedEntries = 7;

    const std::string text = ConsoleWindow::formatLogExport({warning, error, info}, {2, 1, 3}, filters, metadata);
    EXPECT_NE(text.find("Generated: 2026-12-24 03:20:01.123"), std::string::npos) << text;
    EXPECT_NE(text.find("Editor: 1.2.3"), std::string::npos) << text;
    EXPECT_NE(text.find("Platform: Android"), std::string::npos) << text;
    EXPECT_NE(text.find("Project: Game (/storage/Game)"), std::string::npos) << text;
    EXPECT_NE(text.find("Stored console entries: 7"), std::string::npos) << text;
    EXPECT_NE(text.find("Severity: Info=on, Warnings=off, Errors=on"), std::string::npos) << text;
    EXPECT_NE(text.find("Search: \"build\" (match case: on)"), std::string::npos) << text;
    EXPECT_NE(text.find("Hidden categories: audio, (none)"), std::string::npos) << text;
    EXPECT_NE(text.find("Events only: on"), std::string::npos) << text;
    EXPECT_NE(text.find("Collapse identical entries: on"), std::string::npos) << text;
    EXPECT_NE(text.find("Matched entries: 6 (visible rows: 3)"), std::string::npos) << text;
    EXPECT_NE(text.find("Warnings included: 2"), std::string::npos) << text;
    EXPECT_NE(text.find("Errors included: 1"), std::string::npos) << text;
    EXPECT_NE(text.find("occurrences: 2 (merged by Collapse)"), std::string::npos) << text;

    const std::string empty = ConsoleWindow::formatLogExport({}, {}, filters, metadata);
    EXPECT_NE(empty.find("(no entries match the active filters)"), std::string::npos) << empty;
}

TEST(ConsoleWindow, FilteredExportUsesActiveSeveritySearchCategoryAndCollapse) {
    if (!Out::memorySinkId()) Out::startLogging();
    Out::clearConsole();
    {
        ConsoleWindow window;
        Out::info("alpha info");
        Out::warning("beta warning");
        Out::error("gamma error");

        window.setSeverityFilter(ConsoleWindow::SEVERITY_ERROR_MESSAGE, false);
        std::string text = window.exportFilteredText();
        EXPECT_NE(text.find("Stored console entries: 3"), std::string::npos) << text;
        EXPECT_NE(text.find("Severity: Info=on, Warnings=on, Errors=off"), std::string::npos) << text;
        EXPECT_NE(text.find("alpha info"), std::string::npos) << text;
        EXPECT_NE(text.find("beta warning"), std::string::npos) << text;
        EXPECT_EQ(text.find("gamma error"), std::string::npos) << text;

        window.setSearchText("beta");
        text = window.exportFilteredText();
        EXPECT_NE(text.find("Search: \"beta\""), std::string::npos) << text;
        EXPECT_NE(text.find("beta warning"), std::string::npos) << text;
        EXPECT_EQ(text.find("alpha info"), std::string::npos) << text;

        window.setSearchText("");
        window.setHiddenCategories({"editor"});
        text = window.exportFilteredText();
        EXPECT_NE(text.find("Hidden categories: editor"), std::string::npos) << text;
        EXPECT_NE(text.find("(no entries match the active filters)"), std::string::npos) << text;

        window.setHiddenCategories({});
        window.setCollapse(true);
        Out::warning("beta warning");
        text = window.exportFilteredText();
        EXPECT_NE(text.find("Collapse identical entries: on"), std::string::npos) << text;
        EXPECT_NE(text.find("occurrences: 2 (merged by Collapse)"), std::string::npos) << text;
    }
    Out::clearConsole();
}

TEST(ConsoleWindow, SelectionHandlesGapsBetweenMonotonicIds) {
    if (!Out::memorySinkId()) Out::startLogging();
    Out::clearConsole();
    ConsoleWindow window;
    Out::build("retained selection record");
    const uint64_t first = Out::lastLogId();
    ASSERT_TRUE(window.selectLog(first));

    Out::build("record cleared before the window pulls it");
    const uint64_t gap = Out::lastLogId();
    Out::clearConsole();
    Out::build("newer selection record");
    const uint64_t last = Out::lastLogId();
    ASSERT_GT(last, gap);
    ASSERT_TRUE(window.selectLog(last));
    EXPECT_FALSE(window.selectLog(gap));
    ASSERT_TRUE(window.selectLog(first));
    const auto state = window.viewState(0);
    EXPECT_TRUE(state.hasSelection);
    EXPECT_EQ(state.selectedId, first);
    Out::clearConsole();
}

}  // namespace ConsoleWindowTest_cpp
