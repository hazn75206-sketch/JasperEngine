// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "hub/ProjectHubWindow.h"
#include "util/UiItemLocator.h"
#include "player/LaunchOptions.h"
#include "window/EditorModal.h"

#include "AppSettings.h"
#include "Backend.h"
#include "Platform.h"
#include "Theme.h"
#include "external/IconsFontAwesome6.h"
#include "hub/HubPaths.h"
#include "hub/TemplateCardLayout.h"
#include "pixelart/PixelArtSettings.h"
#include "texture/TextureData.h"
#include "util/FileUtils.h"
#include "util/TextFit.h"
#include "util/UIProbe.h"
#include "widget/ColorMath.h"

#include "imgui.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>

using namespace jasperengine;
using namespace jasperengine::editor;

namespace fs = std::filesystem;

namespace {

    constexpr const char* kRemoveProjectPopup = "Remove Project##HubRemoveProject";

    void copyText(std::array<char, 128>& out, const std::string& text) {
        std::snprintf(out.data(), out.size(), "%s", text.c_str());
    }

    template <size_t N>
    void copyPath(std::array<char, N>& out, const fs::path& path) {
        std::snprintf(out.data(), out.size(), "%s", FileUtils::pathToUtf8(path).c_str());
    }

    fs::path homeDirectory() {
#ifdef _WIN32
        const char* home = std::getenv("USERPROFILE");
#else
        const char* home = std::getenv("HOME");
#endif
        return home && *home ? fs::path(home) : fs::current_path();
    }

    ImU32 accent(const std::string& hex) {
        Vector4 srgb;
        if (!colormath::fromHex(hex, srgb)) return IM_COL32(90, 103, 167, 255);
        return IM_COL32(colormath::toByte(srgb.x), colormath::toByte(srgb.y), colormath::toByte(srgb.z), 255);
    }

    // a text field's width with `button` beside it on the same line: `preferred`, or less where the
    // page is narrower, so the button stays on the page
    float fieldBesideButton(float preferred, const char* button) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const float buttonWidth = ImGui::CalcTextSize(button).x + 2.0f * style.FramePadding.x + style.ItemSpacing.x;
        return std::max(Theme::dpi(80.0f), std::min(preferred, ImGui::GetContentRegionAvail().x - buttonWidth));
    }

    // a key over a file's thumbnail, refreshed when the file changes
    std::string fileKey(const fs::path& file) {
        std::error_code ec;
        const auto time = fs::last_write_time(file, ec);
        return file.generic_string() + "@" + std::to_string(ec ? 0 : (long long)time.time_since_epoch().count());
    }

}

hub::LaunchOptions& hub::launchOptions() {
    static LaunchOptions options;
    return options;
}

fs::path ProjectHubWindow::defaultLocation() {
    const fs::path last = AppSettings::getHubLastLocation();
#ifdef __ANDROID__
    if (!last.empty()) {
        const std::string privatePrefix = homeDirectory().generic_string();
        const std::string lastText = last.generic_string();
        const bool underPrivate = !privatePrefix.empty() &&
                                  (lastText == privatePrefix ||
                                   (lastText.size() > privatePrefix.size() && lastText.compare(0, privatePrefix.size(), privatePrefix) == 0 &&
                                    lastText[privatePrefix.size()] == '/'));
        if (!underPrivate) return last;
    }
    if (const char* documents = std::getenv("JASPERENGINE_DOCUMENTS_DIR"); documents && *documents) {
        return fs::path(documents) / "JasperEngine Projects";
    }
#else
    if (!last.empty()) return last;
#endif
    return homeDirectory() / "JasperEngine Projects";
}

std::string ProjectHubWindow::createProblem(const std::string& name, const fs::path& parent) {
    const std::string folder = hub::folderName(name);
    if (folder.empty()) return "The project needs a name.";
    if (parent.empty()) return "Pick a location.";
    const std::string problem = hub::targetProblem(parent / folder);
    return problem.empty() ? std::string() : problem + ".";
}

void ProjectHubWindow::open(Page which) {
    fileBrowser.close();
    visible = true;
    page = which;
    templatesLoaded = false;
    projectsMessage.clear();
    createMessage.clear();
    openMessage.clear();
    if (projectName[0] == '\0') copyText(projectName, "New Project");
    if (location[0] == '\0') copyPath(location, defaultLocation());
    if (importLocation[0] == '\0') copyPath(importLocation, defaultLocation());
    startSweep(true);
}

void ProjectHubWindow::close() {
    fileBrowser.close();
    visible = false;
}

hub::staging::Scope ProjectHubWindow::leftoverScope() {
    hub::staging::Scope scope;
    std::set<fs::path> parents = {defaultLocation(), hub::templates::userDirectory(AppSettings::getConfigDirectory()) / ".staging"};
    for (const hub::RecentProject& project : AppSettings::getRecentProjectRecords()) {
        parents.insert(project.path.parent_path());
        scope.projects.push_back(project.path);
    }
    scope.parents.assign(parents.begin(), parents.end());
    return scope;
}

void ProjectHubWindow::startSweep(bool knownParents) {
    if (sweepTask.valid()) {
        sweepAgain = true;
        return;
    }
    const hub::staging::Scope scope = knownParents ? leftoverScope() : hub::staging::Scope();
    sweepTask = std::async(std::launch::async, [scope, removals = std::move(removalRequests)]() {
        SweepDone done;
        for (const fs::path& folder : removals) hub::staging::removeLeftover(folder, done.removalError);
        done.leftovers = hub::staging::sweep(scope).leftovers;
        return done;
    });
    removalRequests.clear();
}

bool ProjectHubWindow::pollSweep() {
    if (!sweepTask.valid() || sweepTask.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    SweepDone done = sweepTask.get();
    leftovers = std::move(done.leftovers);
    leftoverMessage = std::move(done.removalError);
    if (sweepAgain) {
        sweepAgain = false;
        startSweep(true);
    }
    return true;
}

Texture* ProjectHubWindow::thumbnail(const std::string& key, const fs::path& file) {
    auto it = thumbnails.find(key);
    if (it == thumbnails.end()) {
        std::error_code ec;
        if (file.empty() || !fs::exists(file, ec)) return nullptr;
        Thumbnail& t = thumbnails[key];
        const std::string path = file.string();
        t.pending = std::async(std::launch::async, [path]() {
            auto data = std::make_shared<TextureData>();
            if (!data->loadTextureFromFile(path.c_str())) data.reset();
            return data;
        });
        return nullptr;
    }
    Thumbnail& t = it->second;
    if (!t.texture && !t.failed && t.pending.valid() && t.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        std::shared_ptr<TextureData> data = t.pending.get();
        if (data) {
            t.texture = std::make_unique<Texture>();
            t.texture->setData("editor:hub:" + key, *data);
            t.texture->load();
        } else {
            t.failed = true;
        }
    }
    return t.texture.get();
}

void ProjectHubWindow::pollProjectRemoval() {
    if (!removeTask.valid() || removeTask.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    ProjectRemovalDone done = removeTask.get();
    const std::string label = removingName.empty() ? done.path.filename().string() : removingName;
    if (done.error.empty()) {
        const bool saved = AppSettings::forgetProject(done.path);
        eraseProjectThumbnails(done.path);
        if (saved) projectsMessage = "Deleted \"" + label + "\".";
        else projectsMessage = "Deleted the folder for \"" + label + "\", but the project list could not be saved.";
    } else {
        projectsMessage = "Could not delete \"" + label + "\": " + done.error + ".";
    }
    removingProject.clear();
    removingName.clear();
}

void ProjectHubWindow::removeProjectFromList(const hub::RecentProject& project) {
    const std::string label = project.name.empty() ? project.path.filename().string() : project.name;
    const bool saved = AppSettings::forgetProject(project.path);
    eraseProjectThumbnails(project.path);
    if (saved) projectsMessage = "Removed \"" + label + "\" from the list.";
    else projectsMessage = "Could not remove \"" + label + "\" from the list: the settings could not be saved.";
}

void ProjectHubWindow::eraseProjectThumbnails(const fs::path& dir) {
    const std::string prefix = dir.generic_string() + "/";
    for (auto it = thumbnails.begin(); it != thumbnails.end();) {
        if (it->first.rfind(prefix, 0) == 0) it = thumbnails.erase(it);
        else ++it;
    }
}

void ProjectHubWindow::startProjectRemoval(const fs::path& dir, const std::string& name) {
    if (removeTask.valid()) {
        projectsMessage = "Another project is already being deleted.";
        return;
    }
    const std::string label = name.empty() ? dir.filename().string() : name;
    const std::string problem = hub::deleteProblem(dir);
    if (!problem.empty()) {
        projectsMessage = "Could not delete \"" + label + "\": " + problem + ".";
        return;
    }
    removingProject = dir;
    removingName = name;
    removeTask = std::async(std::launch::async, [dir]() {
        ProjectRemovalDone done;
        done.path = dir;
        hub::deleteProject(dir, done.error);
        return done;
    });
    projectsMessage = "Deleting \"" + label + "\"...";
}

void ProjectHubWindow::drawProjectRemovalModal() {
    if (removeConfirmPath.empty()) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float margin = Theme::dpi(12.0f);
    float dialogWidth = Theme::dpi(540.0f);
    float maxHeight = 1.0e9f;
    if (viewport) {
        const ImVec2 workSize = viewport->WorkSize;
        ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (workSize.x > 0.0f && workSize.y > 0.0f) {
            dialogWidth = std::min(dialogWidth, std::max(Theme::dpi(240.0f), workSize.x - margin * 2.0f));
            maxHeight = std::max(1.0f, workSize.y - margin * 2.0f);
        }
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(dialogWidth, 0.0f), ImVec2(dialogWidth, maxHeight));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar;
    if (!EditorModal::begin(kRemoveProjectPopup, nullptr, flags)) return;
    const float contentLeft = ImGui::GetCursorPosX();
    const float contentRight = contentLeft + ImGui::GetContentRegionAvail().x;
    const std::string label = removeConfirmName.empty() ? removeConfirmPath.filename().string() : removeConfirmName;
    const std::string labelLine = "Project: " + label;
    const std::string pathLine = "Folder: " + FileUtils::pathToUtf8(removeConfirmPath);
    const float cancelWidth = Theme::dpi(81.0f);
    const float cancelHeight = Theme::dpi(26.0f);
    ImGui::TextUnformatted("Remove Project");
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), contentRight - cancelWidth));
    const bool cancelClicked = EditorModal::button(ICON_FA_XMARK " cancel", "cancel", ImVec2(cancelWidth, cancelHeight)) ||
                               ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    EditorModal::message("Remove \"" + label + "\" from the Project Hub list, or delete its folder and all of its files permanently.");
    ImGui::Spacing();
    ImGui::TextWrapped("%s", labelLine.c_str());
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
    ImGui::TextDisabled("%s", pathLine.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    ImGui::TextWrapped("Remove from List only hides the project here. Delete Project permanently removes the project folder and everything in it.");
    ImGui::Dummy(ImVec2(0.0f, Theme::dpi(8.0f)));
    const ImVec4 white(1.0f, 1.0f, 1.0f, 1.0f);
    const ImVec4 black(0.0f, 0.0f, 0.0f, 1.0f);
    const ImVec4 danger = Theme::Colors::ErrorText;
    auto shade = [](const ImVec4& color, float factor) {
        return ImVec4(color.x * factor, color.y * factor, color.z * factor, color.w);
    };
    auto coloredButton = [&](const char* text, const char* choice, const ImVec2& size, const ImVec4& background, const ImVec4& foreground) {
        ImGui::PushStyleColor(ImGuiCol_Button, background);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, shade(background, 0.94f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, shade(background, 0.88f));
        ImGui::PushStyleColor(ImGuiCol_Text, foreground);
        const bool pressed = EditorModal::button(text, choice, size);
        ImGui::PopStyleColor(4);
        return pressed;
    };
    const float removeWidth = Theme::dpi(141.0f);
    const float deleteWidth = Theme::dpi(128.0f);
    const float buttonHeight = Theme::dpi(30.0f);
    const float actionGap = Theme::dpi(16.0f);
    const float rowStart = ImGui::GetCursorPosX();
    const float rowWidth = removeWidth + actionGap + deleteWidth;
    float rowX = std::max(rowStart, contentLeft + Theme::dpi(96.0f));
    if (rowX + rowWidth > contentRight + 0.5f) rowX = rowStart;
    ImGui::SetCursorPosX(rowX);
    const bool removeList = coloredButton(ICON_FA_MINUS " Remove from List", "remove_from_list", ImVec2(removeWidth, buttonHeight), white, black);
    if (rowX + rowWidth <= contentRight + 0.5f) {
        ImGui::SameLine(0.0f, actionGap);
    } else {
        ImGui::SetCursorPosX(rowStart);
    }
    const bool deleteProject = coloredButton(ICON_FA_TRASH_CAN " Delete Project", "delete_project", ImVec2(deleteWidth, buttonHeight), danger, white);
    if (removeList) {
        hub::RecentProject project;
        project.path = removeConfirmPath;
        project.name = removeConfirmName;
        removeProjectFromList(project);
        removeConfirmPath.clear();
        removeConfirmName.clear();
        ImGui::CloseCurrentPopup();
    } else if (deleteProject) {
        const fs::path dir = removeConfirmPath;
        const std::string name = removeConfirmName;
        removeConfirmPath.clear();
        removeConfirmName.clear();
        startProjectRemoval(dir, name);
        ImGui::CloseCurrentPopup();
    } else if (cancelClicked) {
        removeConfirmPath.clear();
        removeConfirmName.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

Texture* ProjectHubWindow::thumbnailFromBytes(const std::string& key, const std::vector<uint8_t>& png) {
    if (png.empty()) return nullptr;
    auto it = thumbnails.find(key);
    if (it == thumbnails.end()) {
        Thumbnail& t = thumbnails[key];
        std::vector<uint8_t> bytes = png;
        t.pending = std::async(std::launch::async, [bytes]() mutable {
            auto data = std::make_shared<TextureData>();
            if (!data->loadTextureFromMemory(bytes.data(), (unsigned int)bytes.size())) data.reset();
            return data;
        });
        return nullptr;
    }
    return thumbnail(key, fs::path());
}

void ProjectHubWindow::show() {
    if (!visible) return;
    pollProjectRemoval();
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::SetNextWindowViewport(viewport->ID);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (ImGui::Begin(WINDOW_NAME, nullptr, flags)) {
        // Esc: back to the project open behind the hub
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive() && !fileBrowser.isOpen() && actions.hasProject &&
            actions.hasProject() && !import.running()) {
            close();
        }
        drawNavigation();
        ImGui::SameLine();
        ImGui::BeginChild("##hubPage", ImVec2(0, 0), ImGuiChildFlags_Borders);
        switch (page) {
            case Page::Projects: drawProjects(); break;
            case Page::NewProject: drawNewProject(); break;
            case Page::Open: drawOpen(); break;
            case Page::Import: drawImport(); break;
        }
        ImGui::EndChild();
        fileBrowser.show();
    }
    ImGui::End();
}

void ProjectHubWindow::drawNavigation() {
    ImGui::BeginChild("##hubNavigation", ImVec2(Theme::dpi(190.0f), 0), ImGuiChildFlags_Borders);
    ImGui::TextUnformatted("JasperEngine");
    ImGui::TextDisabled("Project Hub");
    ImGui::Separator();
    struct Item {
        const char* label;
        Page page;
    };
    for (const Item& item : {Item{ICON_FA_FOLDER_OPEN "  Projects", Page::Projects}, Item{ICON_FA_PLUS "  New Project", Page::NewProject},
                             Item{ICON_FA_FOLDER "  Open", Page::Open}, Item{ICON_FA_DOWNLOAD "  Import", Page::Import}}) {
        if (ImGui::Selectable(item.label, page == item.page, 0, ImVec2(0, ImGui::GetFrameHeight()))) page = item.page;
        UIProbe::item("hub.page." + std::to_string((int)item.page));
    }
    if (actions.hasProject && actions.hasProject()) {
        ImGui::Separator();
        if (ImGui::Selectable(ICON_FA_ARROW_LEFT "  Back to Project (Esc)")) close();
    }
    ImGui::EndChild();
}

void ProjectHubWindow::drawLeftovers() {
    if (leftovers.empty()) {
        if (!leftoverMessage.empty()) textfit::wrappedColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), leftoverMessage.c_str());
        return;
    }
    const std::string header = "Leftover Folders (" + std::to_string(leftovers.size()) + ")###hubLeftovers";
    if (!ImGui::CollapsingHeader(header.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) return;
    ImGui::TextWrapped("A stopped import or template copy may have left these, and they may hold your files, so the Hub does not remove them by itself.");
    if (!leftoverMessage.empty()) textfit::wrappedColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), leftoverMessage.c_str());
    const bool working = sweepTask.valid();
    for (size_t i = 0; i < leftovers.size(); i++) {
        const hub::staging::Leftover& leftover = leftovers[i];
        const std::string probe = "hub.leftover." + std::to_string(i);
        ImGui::PushID(leftover.folder.generic_string().c_str());
        ImGui::BeginGroup();
        textfit::text(FileUtils::pathToUtf8(leftover.folder).c_str());
        textfit::wrappedDisabled(leftover.reason.c_str());
        ImGui::EndGroup();
        ImGui::BeginDisabled(working);
        if (ImGui::SmallButton(ICON_FA_FOLDER_OPEN " Show in Folder")) {
            std::string error;
            if (!Platform::openWithSystemDefault(FileUtils::pathToUtf8(leftover.folder), &error)) leftoverMessage = error;
        }
        UIProbe::item(probe + ".show");
        ImGui::SameLine();
        if (removalToConfirm == leftover.folder) {
            ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), "Delete this folder and all its files?");
            ImGui::SameLine();
            const bool remove = ImGui::SmallButton(ICON_FA_TRASH_CAN " Delete");
            UIProbe::item(probe + ".delete");
            ImGui::SameLine();
            const bool keep = ImGui::SmallButton(ICON_FA_CHECK " Keep");
            UIProbe::item(probe + ".keep");
            if (remove) {
                removalRequests.push_back(leftover.folder);
                startSweep(true);
            }
            if (remove || keep) removalToConfirm.clear();
        } else {
            if (ImGui::SmallButton(ICON_FA_MINUS " Remove")) removalToConfirm = leftover.folder;
            UIProbe::item(probe + ".remove");
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::Separator();
}

void ProjectHubWindow::drawProjects() {
    ImGui::TextUnformatted("Projects");
    ImGui::SetNextItemWidth(Theme::dpi(260.0f));
    ImGui::InputTextWithHint("##hubSearch", ICON_FA_MAGNIFYING_GLASS " Search", search.data(), search.size());
    ImGui::SameLine();
    static const char* const kSorts[] = {"Last Opened", "Name"};
    int sortIndex = (int)sort;
    ImGui::SetNextItemWidth(Theme::dpi(130.0f));
    if (ImGui::Combo("##hubSort", &sortIndex, kSorts, 2)) sort = (hub::recent::Sort)sortIndex;

    std::vector<hub::RecentProject> records = AppSettings::getRecentProjectRecords();
    const std::vector<hub::RecentProject> rows = hub::recent::listed(records, sort, search.data());
    auto samePath = [](const fs::path& a, const fs::path& b) {
        if (a.empty() || b.empty()) return false;
        std::error_code ec;
        if (fs::equivalent(a, b, ec)) return true;
        return a.lexically_normal() == b.lexically_normal();
    };
    auto findProject = [&](const fs::path& path) -> const hub::RecentProject* {
        for (const hub::RecentProject& project : rows) {
            if (samePath(project.path, path)) return &project;
        }
        return nullptr;
    };

    const ImGuiStyle& style = ImGui::GetStyle();
    const float gap = style.ItemSpacing.x;
    bool changed = false;
    bool removedFromList = false;
    bool openRemovePopup = false;
    bool editClicked = false;
    bool pinClicked = false;
    bool removeClicked = false;
    bool deleteClicked = false;

    if (!rows.empty()) {
        if (!findProject(selectedProject)) selectedProject = rows.front().path;
        if (const hub::RecentProject* project = findProject(selectedProject)) {
            std::error_code ec;
            const bool missing = !fs::exists(project->path / "project.yaml", ec);
            const bool deleting = removeTask.valid() && samePath(project->path, removingProject);
            const bool isOpenProject = actions.isProjectOpen && actions.isProjectOpen(project->path);
            const char* pinLabel = project->pinned ? ICON_FA_THUMBTACK " Unpin" : ICON_FA_THUMBTACK " Pin";
            const float buttonHeight = Theme::dpi(26.0f);
            const float pinWidth = std::max(Theme::dpi(65.0f), ImGui::CalcTextSize(pinLabel).x + 2.0f * style.FramePadding.x);
            const float deleteWidth = Theme::dpi(147.0f);
            const float removeWidth = Theme::dpi(161.0f);
            const float editWidth = Theme::dpi(76.0f);
            const float totalWidth = pinWidth + deleteWidth + removeWidth + editWidth + 3.0f * gap;
            const float lineStart = ImGui::GetCursorPosX();
            const float rightEdge = lineStart + ImGui::GetContentRegionAvail().x;
            const float afterControls = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + ImGui::GetScrollX() + gap;
            const bool onControlsRow = rightEdge - totalWidth >= afterControls;
            float nextX = onControlsRow ? rightEdge - totalWidth : std::max(lineStart, rightEdge - totalWidth);
            bool first = true;
            auto actionButton = [&](const char* text, const char* probe, float width, bool enabled) {
                if (first) {
                    if (onControlsRow) ImGui::SameLine(nextX);
                    else ImGui::SetCursorPosX(nextX);
                } else if (nextX + width <= rightEdge + 0.5f) {
                    ImGui::SameLine(0.0f, gap);
                } else {
                    nextX = lineStart;
                    ImGui::SetCursorPosX(nextX);
                }
                ImGui::BeginDisabled(!enabled);
                const bool pressed = ImGui::Button(text, ImVec2(width, buttonHeight));
                ImGui::EndDisabled();
                UIProbe::item(probe);
                first = false;
                nextX += width + gap;
                return pressed;
            };
            pinClicked = actionButton(pinLabel, "hub.project.pin", pinWidth, !missing);
            deleteClicked = actionButton(ICON_FA_TRASH_CAN " Delete Project", "hub.project.delete", deleteWidth,
                                         !missing && !removeTask.valid() && !isOpenProject);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                if (isOpenProject) ImGui::SetTooltip("Close the project before deleting its folder");
                else if (removeTask.valid()) ImGui::SetTooltip("A project is being deleted");
            }
            removeClicked = actionButton(ICON_FA_MINUS " Remove from List", "hub.project.remove", removeWidth, true);
            editClicked = actionButton(ICON_FA_PEN_TO_SQUARE " Edit", "hub.project.edit", editWidth,
                                       !missing && !deleting && actions.openProject != nullptr);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Open this project in the editor");
        }
    }
    if (!projectsMessage.empty()) textfit::wrappedColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), projectsMessage.c_str());
    ImGui::Separator();
    drawLeftovers();
    if (rows.empty()) {
        textfit::wrappedDisabled(records.empty() ? "No recent projects: make one in New Project, or Open or Import one." : "No project matches.");
        return;
    }

    const auto now = std::chrono::system_clock::now();
    const float thumbWidth = Theme::dpi(160.0f), thumbHeight = Theme::dpi(90.0f);
    // the row holds the thumbnail and its three lines of text, whichever is taller
    const float rowHeight = std::max(thumbHeight, 3.0f * ImGui::GetTextLineHeightWithSpacing());

    ImGui::BeginChild("##hubProjectList", ImVec2(0, 0), ImGuiChildFlags_Borders);
    for (const hub::RecentProject& project : rows) {
        std::error_code ec;
        const bool missing = !fs::exists(project.path / "project.yaml", ec);
        ImGui::PushID(project.path.generic_string().c_str());
        const ImVec2 rowMin = ImGui::GetCursorScreenPos();
        const float rowWidth = ImGui::GetContentRegionAvail().x;
        const bool selected = samePath(project.path, selectedProject);
        const bool clicked = ImGui::Selectable("##row", selected, ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_AllowOverlap,
                                               ImVec2(0, rowHeight + style.ItemSpacing.y));
        const bool open = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (clicked) selectedProject = project.path;
        const bool isOpenProject = actions.isProjectOpen && actions.isProjectOpen(project.path);
        if (ImGui::BeginPopupContextItem("##projectMenu")) {
            if (ImGui::MenuItem(project.pinned ? "Unpin" : "Pin")) {
                hub::recent::setPinned(records, project.path, !project.pinned);
                changed = true;
            }
            if (ImGui::MenuItem("Remove from List")) {
                removeProjectFromList(project);
                removedFromList = true;
            }
            if (ImGui::MenuItem("Delete Project", nullptr, false, !missing && !removeTask.valid() && !isOpenProject)) {
                removeConfirmPath = project.path;
                removeConfirmName = project.name;
                openRemovePopup = true;
            }
            ImGui::EndPopup();
        }
        // the row's content over the selectable: thumbnail, then the text across the list
        ImGui::SetCursorScreenPos(rowMin);
        if (missing) ImGui::BeginDisabled();
        const fs::path thumbFile = project.thumbnail.empty() ? project.path / ".jasperengine" / "user" / "hub-thumbnail.png" : project.thumbnail;
        Texture* texture = missing ? nullptr : thumbnail(fileKey(thumbFile), thumbFile);
        if (texture && texture->getRender()) {
            ImGui::Image(Backend::getImGuiTexture(texture->getRender()), ImVec2(thumbWidth, thumbHeight));
        } else {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddRectFilled(at, ImVec2(at.x + thumbWidth, at.y + thumbHeight), IM_COL32(45, 45, 50, 255), 4.0f);
            ImGui::Dummy(ImVec2(thumbWidth, thumbHeight));
        }
        ImGui::SameLine();
        const float textWidth = std::max(Theme::dpi(40.0f), rowWidth - thumbWidth - style.ItemSpacing.x);
        ImGui::BeginGroup();
        textfit::text((std::string(project.pinned ? ICON_FA_THUMBTACK " " : "") + project.name).c_str(), textWidth);
        ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
        textfit::text(FileUtils::pathToUtf8(project.path).c_str(), textWidth);
        textfit::text(missing ? "Missing: moved or deleted" : hub::recent::openedAgo(project.lastOpened, now).c_str(), textWidth);
        ImGui::PopStyleColor();
        ImGui::EndGroup();
        if (missing) ImGui::EndDisabled();
        // Advance to the next row through an item so ImGui grows the child's content bounds
        // without complaining about a bare SetCursorPos/SetCursorScreenPos past the last row.
        ImGui::SetCursorScreenPos(ImVec2(rowMin.x, rowMin.y + rowHeight));
        ImGui::Dummy(ImVec2(0.0f, 0.0f));
        ImGui::PopID();
        if (open && !missing && actions.openProject) actions.openProject(project.path);
        if (changed || removedFromList) break;
    }
    ImGui::EndChild();

    const hub::RecentProject* selected = removedFromList ? nullptr : findProject(selectedProject);
    if (!selected && !removedFromList) {
        selectedProject = rows.front().path;
        selected = &rows.front();
    }
    if (selected) {
        if (editClicked && actions.openProject) actions.openProject(selected->path);
        if (pinClicked) {
            hub::recent::setPinned(records, selected->path, !selected->pinned);
            changed = true;
        }
        if (removeClicked) {
            removeProjectFromList(*selected);
            removedFromList = true;
            selectedProject.clear();
        }
        if (deleteClicked) {
            removeConfirmPath = selected->path;
            removeConfirmName = selected->name;
            openRemovePopup = true;
        }
    }
    if (changed && !removedFromList) AppSettings::setRecentProjectRecords(records);
    if (openRemovePopup) ImGui::OpenPopup(kRemoveProjectPopup);
    drawProjectRemovalModal();
}

void ProjectHubWindow::drawNewProject() {
    if (!templatesLoaded) {
        std::vector<std::string> errors;
        templateList = hub::templates::all(hub::templates::userDirectory(AppSettings::getConfigDirectory()), &errors);
        templatesLoaded = true;
        createMessage = errors.empty() ? std::string() : errors.front();
        if (!hub::templates::find(templateList, selectedTemplate) && !templateList.empty()) selectedTemplate = templateList.front().id;
    }
    ImGui::TextUnformatted("New Project");
    ImGui::Separator();
    for (int section = 0; section < 2; section++) {
        const bool builtIn = section == 0;
        std::vector<const hub::ProjectTemplate*> shown;
        std::vector<hub::TemplateCardText> texts;
        for (const hub::ProjectTemplate& t : templateList) {
            if (t.builtIn != builtIn) continue;
            shown.push_back(&t);
            texts.push_back({t.name, t.description});
        }
        if (shown.empty() && builtIn) continue;
        ImGui::SeparatorText(builtIn ? "Built-in" : "My Templates");
        if (shown.empty()) {
            ImGui::TextWrapped("File > Save Project as Template... adds the open project here.");
            continue;
        }
        const hub::TemplateCardGrid grid = hub::layoutTemplateCards(texts, ImGui::GetContentRegionAvail().x);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const float rounding = Theme::dpi(6.0f);
        for (size_t i = 0; i < shown.size(); i++) {
            const hub::ProjectTemplate& t = *shown[i];
            const hub::TemplateCardRect& card = grid.cards[i];
            const ImVec2 min(origin.x + card.min.x, origin.y + card.min.y);
            const ImVec2 max(origin.x + card.max.x, origin.y + card.max.y);
            const float pictureBottom = origin.y + card.pictureBottom;
            ImGui::PushID(t.id.c_str());
            ImGui::SetCursorScreenPos(min);
            if (ImGui::InvisibleButton("##card", ImVec2(max.x - min.x, max.y - min.y))) selectedTemplate = t.id;
            UIProbe::item("hub.card." + t.id);
            const bool hovered = ImGui::IsItemHovered();
            const bool selected = selectedTemplate == t.id;
            drawList->AddRectFilled(min, max, selected ? IM_COL32(60, 70, 110, 255) : (hovered ? IM_COL32(50, 50, 58, 255) : IM_COL32(38, 38, 44, 255)), rounding);
            Texture* texture = thumbnailFromBytes("template:" + t.id + (t.builtIn ? ":builtin" : ":user"), t.thumbnailPng);
            if (texture && texture->getRender()) {
                drawList->AddImageRounded(Backend::getImGuiTexture(texture->getRender()), min, ImVec2(max.x, pictureBottom), ImVec2(0, 0), ImVec2(1, 1),
                                          IM_COL32_WHITE, rounding, ImDrawFlags_RoundCornersTop);
            }
            // the accent bar
            drawList->AddRectFilled(ImVec2(min.x, pictureBottom - Theme::dpi(4.0f)), ImVec2(max.x, pictureBottom), accent(t.accentColor));
            drawList->AddText(ImVec2(origin.x + card.namePos.x, origin.y + card.namePos.y), IM_COL32(240, 240, 240, 255), card.name.c_str());
            drawList->AddText(nullptr, 0.0f, ImVec2(origin.x + card.descriptionPos.x, origin.y + card.descriptionPos.y), IM_COL32(170, 170, 170, 255),
                              card.description.c_str(), nullptr, card.wrapWidth);
            if (selected) drawList->AddRect(min, max, IM_COL32(120, 160, 255, 255), rounding, 0, Theme::dpi(2.0f));
            // the whole text where the card cut it, and the description wherever it is read in full
            if (hovered && (card.cut || !t.description.empty())) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
                if (card.cut) ImGui::TextUnformatted(t.name.c_str());
                if (!t.description.empty()) ImGui::TextUnformatted(t.description.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::PopID();
        }
        // the next widgets go under the tallest row, whatever the cards hold
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(grid.size);
    }
    ImGui::Separator();
    ImGui::TextUnformatted("Project Name");
    ImGui::SetNextItemWidth(std::min(Theme::dpi(320.0f), ImGui::GetContentRegionAvail().x));
    ImGui::InputText("##hubProjectName", projectName.data(), projectName.size());
    ImGui::TextUnformatted("Location");
    ImGui::SetNextItemWidth(fieldBesideButton(Theme::dpi(420.0f), ICON_FA_FOLDER_OPEN " Browse..."));
    ImGui::InputText("##hubLocation", location.data(), location.size());
    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_FOLDER_OPEN " Browse...##location")) {
        const fs::path start = location[0] == '\0' ? defaultLocation() : FileUtils::pathFromUtf8(location.data());
        fileBrowser.openFolder(start, "Choose Project Location", [this](const fs::path& dir) {
            copyPath(location, dir);
            createMessage.clear();
        });
    }
    const fs::path parent = FileUtils::pathFromUtf8(location.data());
    const std::string problem = createProblem(projectName.data(), parent);
    const hub::ProjectTemplate* chosen = hub::templates::find(templateList, selectedTemplate);
    // S42 R21: a pixel-art template asks for its base resolution (R2's list, or Custom)
    const std::vector<pixelart::PixelArtScreen>& bases = pixelart::presetBaseResolutions();
    const bool customBase = pixelArtBase < 0 || pixelArtBase >= (int)bases.size();
    if (chosen && chosen->pixelArt) {
        ImGui::TextUnformatted("Base Resolution");
        ImGui::SetNextItemWidth(Theme::dpi(160.0f));
        const std::string current = customBase ? std::string("Custom")
                                               : std::to_string(bases[(size_t)pixelArtBase].width) + "x" + std::to_string(bases[(size_t)pixelArtBase].height);
        if (ImGui::BeginCombo("##hubPixelArtBase", current.c_str())) {
            for (int i = 0; i < (int)bases.size(); i++) {
                const std::string label = std::to_string(bases[(size_t)i].width) + "x" + std::to_string(bases[(size_t)i].height);
                if (ImGui::Selectable(label.c_str(), i == pixelArtBase)) pixelArtBase = i;
            }
            if (ImGui::Selectable("Custom", customBase)) pixelArtBase = (int)bases.size();
            ImGui::EndCombo();
        }
        if (customBase) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(Theme::dpi(70.0f));
            ImGui::InputInt("##hubPixelArtBaseW", &customBaseWidth, 0);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(Theme::dpi(70.0f));
            ImGui::InputInt("##hubPixelArtBaseH", &customBaseHeight, 0);
            customBaseWidth = std::clamp(customBaseWidth, 16, 4096);
            customBaseHeight = std::clamp(customBaseHeight, 16, 4096);
        }
        textfit::wrappedDisabled("The art's resolution; the window opens at 4x.");
    }
    if (!problem.empty()) textfit::wrappedColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), problem.c_str());
    else textfit::wrappedDisabled(FileUtils::pathToUtf8(parent / hub::folderName(projectName.data())).c_str());
    ImGui::BeginDisabled(!problem.empty() || !chosen);
    if (ImGui::Button(ICON_FA_PLUS " Create", ImVec2(Theme::dpi(120.0f), 0)) && chosen && actions.createProject) {
        std::error_code ec;
        fs::create_directories(parent, ec);
        AppSettings::setHubLastLocation(parent);
        hub::ProjectTemplate info = *chosen;
        if (info.pixelArt) {
            info.baseWidth = customBase ? customBaseWidth : bases[(size_t)pixelArtBase].width;
            info.baseHeight = customBase ? customBaseHeight : bases[(size_t)pixelArtBase].height;
        }
        actions.createProject(info, projectName.data(), parent);
    }
    ImGui::EndDisabled();
    if (!createMessage.empty()) textfit::wrappedColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), createMessage.c_str());
}

void ProjectHubWindow::openFolder(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir / "project.yaml", ec)) {
        openMessage = "Not a JasperEngine project: " + FileUtils::pathToUtf8(dir) + " has no project.yaml.";
        return;
    }
    openMessage.clear();
    if (actions.openProject) actions.openProject(dir);
}

void ProjectHubWindow::drawOpen() {
    ImGui::TextUnformatted("Open");
    ImGui::Separator();
    ImGui::TextWrapped("A JasperEngine project is a folder with a project.yaml.");
    if (ImGui::Button(ICON_FA_FOLDER_OPEN " Open Folder...", ImVec2(Theme::dpi(160.0f), 0))) {
        fileBrowser.openFolder(defaultLocation(), "Open Project", [this](const fs::path& dir) {
            openFolder(dir);
        });
    }
    if (!openMessage.empty()) textfit::wrappedColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), openMessage.c_str());
}

void ProjectHubWindow::drawImport() {
    ImGui::TextUnformatted("Import");
    ImGui::Separator();
    drawLeftovers();
    const bool running = import.running();
    ImGui::BeginDisabled(running);
    if (ImGui::Button(ICON_FA_FILE_ZIPPER " From Zip...")) {
        fileBrowser.openFile(defaultLocation(), "Import Zip Archive", {"zip"}, [this](const fs::path& file) {
            copyPath(importSource, file);
            openMessage.clear();
        });
    }
    ImGui::SameLine();
    textfit::wrappedDisabled("or a Git URL (https://, ssh://, user@host:path):");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##importSource", "https://github.com/team/game.git or a .zip", importSource.data(), importSource.size());
    ImGui::TextUnformatted("Into");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldBesideButton(Theme::dpi(420.0f), ICON_FA_FOLDER_OPEN " Browse..."));
    ImGui::InputText("##importLocation", importLocation.data(), importLocation.size());
    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_FOLDER_OPEN " Browse...##importLocation")) {
        const fs::path start = importLocation[0] == '\0' ? defaultLocation() : FileUtils::pathFromUtf8(importLocation.data());
        fileBrowser.openFolder(start, "Choose Import Location", [this](const fs::path& dir) {
            copyPath(importLocation, dir);
        });
    }
    const std::string source = importSource.data();
    std::string why;
    const bool sourceOk = hub::ProjectImporter::isZipSource(source) || hub::isAcceptedGitUrl(source, why);
    if (!source.empty() && !sourceOk) textfit::wrappedColored(ImVec4(1.0f, 0.6f, 0.3f, 1.0f), why.c_str());
    ImGui::BeginDisabled(source.empty() || !sourceOk);
    if (ImGui::Button(ICON_FA_FILE_IMPORT " Import", ImVec2(Theme::dpi(120.0f), 0))) {
        const fs::path parent = FileUtils::pathFromUtf8(importLocation.data());
        std::error_code ec;
        fs::create_directories(parent, ec);
        AppSettings::setHubLastLocation(parent);
        std::string error;
        importOpened = false;
        if (!import.start(source, parent, AppSettings::getVersionControlSettings().gitPath, error)) openMessage = error;
        startSweep(true);   // what stays in that folder shows here
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    if (running || import.done()) {
        ImGui::Separator();
        ImGui::ProgressBar(import.done() ? 1.0f : import.progress(), ImVec2(-FLT_MIN, 0));
        if (running) {
            if (ImGui::Button(ICON_FA_XMARK " Cancel")) import.cancel();
        } else if (!import.succeeded()) {
            textfit::wrappedColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), ("Import failed: " + import.error()).c_str());
        }
        ImGui::BeginChild("##importLog", ImVec2(0, Theme::dpi(160.0f)), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
        for (const std::string& line : import.logTail(12)) ImGui::TextUnformatted(line.c_str());
        ImGui::EndChild();
        if (import.succeeded() && !importOpened) {
            importOpened = true;
            if (actions.openProject) actions.openProject(import.projectDir());
        }
    }
}
