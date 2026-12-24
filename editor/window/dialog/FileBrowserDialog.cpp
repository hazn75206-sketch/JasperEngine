// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "FileBrowserDialog.h"

#include "Theme.h"
#include "external/IconsFontAwesome6.h"
#include "util/FileUtils.h"
#include "util/TextFit.h"
#include "window/EditorModal.h"
#include "window/Widgets.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <system_error>
#include <utility>

using namespace jasperengine;
using namespace jasperengine::editor;

namespace {

    namespace fs = std::filesystem;

    constexpr const char* kFileBrowserPopupSuffix = "###FileBrowserModal";

    fs::path fileBrowserEnvironmentPath(const char* name) {
        const char* value = std::getenv(name);
        return value && *value ? FileUtils::pathFromUtf8(value) : fs::path();
    }

    bool fileBrowserIsDirectory(const fs::path& path) {
        std::error_code ec;
        return fs::is_directory(path, ec);
    }

    std::string fileBrowserLowerAscii(std::string value) {
        for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return value;
    }

    fs::path fileBrowserHomeDirectory() {
#ifdef _WIN32
        return fileBrowserEnvironmentPath("USERPROFILE");
#else
        return fileBrowserEnvironmentPath("HOME");
#endif
    }

    fs::path fileBrowserDocumentsDirectory() {
        fs::path documents = fileBrowserEnvironmentPath("JASPERENGINE_DOCUMENTS_DIR");
        if (!documents.empty()) return documents;
        const fs::path home = fileBrowserHomeDirectory();
        if (!home.empty()) {
            const fs::path candidate = home / "Documents";
            if (fileBrowserIsDirectory(candidate)) return candidate;
        }
#ifdef __ANDROID__
        const fs::path publicDocuments("/storage/emulated/0/Documents");
        if (fileBrowserIsDirectory(publicDocuments)) return publicDocuments;
#endif
        return {};
    }

    fs::path fileBrowserExistingDirectory(fs::path path) {
        std::error_code ec;
        if (path.empty()) path = fs::current_path(ec);
        if (!ec && path.is_relative()) path = fs::absolute(path, ec);
        if (ec) {
            ec.clear();
            path = fs::current_path(ec);
        }
        while (!path.empty() && !fileBrowserIsDirectory(path)) {
            const fs::path parent = path.parent_path();
            if (parent.empty() || parent == path) break;
            path = parent;
        }
        if (fileBrowserIsDirectory(path)) return path;
        ec.clear();
        const fs::path current = fs::current_path(ec);
        return fileBrowserIsDirectory(current) ? current : fs::path("/");
    }

    struct FileBrowserShortcut {
        const char* icon;
        const char* label;
        const char* id;
        fs::path path;
    };

    std::vector<FileBrowserShortcut> fileBrowserShortcuts() {
        std::vector<FileBrowserShortcut> result;
        const fs::path documents = fileBrowserDocumentsDirectory();
#ifdef __ANDROID__
        fs::path root("/storage/emulated/0");
        if (!documents.empty() && documents.filename() == "Documents") root = documents.parent_path();
        if (fileBrowserIsDirectory(documents)) result.push_back({ICON_FA_FOLDER_OPEN, "Documents", "documents", documents});
        const fs::path downloads = root / "Downloads";
        if (fileBrowserIsDirectory(downloads)) result.push_back({ICON_FA_DOWNLOAD, "Downloads", "downloads", downloads});
        if (fileBrowserIsDirectory(root)) result.push_back({ICON_FA_HARD_DRIVE, "Internal Storage", "storage", root});
#else
        const fs::path home = fileBrowserHomeDirectory();
        if (fileBrowserIsDirectory(home)) result.push_back({ICON_FA_HOUSE, "Home", "home", home});
        if (fileBrowserIsDirectory(documents)) result.push_back({ICON_FA_FOLDER_OPEN, "Documents", "documents", documents});
        if (!documents.empty()) {
            const fs::path downloads = documents.parent_path() / "Downloads";
            if (fileBrowserIsDirectory(downloads)) result.push_back({ICON_FA_DOWNLOAD, "Downloads", "downloads", downloads});
        }
#endif
        return result;
    }

    const char* fileBrowserIconFor(const fs::path& path, bool directory) {
        if (directory) return ICON_FA_FOLDER;
        const std::string extension = fileBrowserLowerAscii(FileUtils::pathToUtf8(path.extension()));
        if (extension == ".zip") return ICON_FA_FILE_ZIPPER;
        return ICON_FA_FILE;
    }

}

void FileBrowserDialog::openFolder(const fs::path& start, const std::string& title, Callback onPick) {
    begin(Mode::Folder, start, title, {}, std::move(onPick));
}

void FileBrowserDialog::openFile(const fs::path& start, const std::string& title, std::vector<std::string> extensions, Callback onPick) {
    begin(Mode::File, start, title, std::move(extensions), std::move(onPick));
}

void FileBrowserDialog::begin(Mode mode, const fs::path& start, const std::string& title, std::vector<std::string> extensions, Callback onPick) {
    m_isOpen = true;
    m_mode = mode;
    m_title = title.empty() ? (mode == Mode::Folder ? "Choose Folder" : "Choose File") : title;
    m_extensions.clear();
    for (std::string extension : extensions) {
        while (!extension.empty() && extension.front() == '.') extension.erase(extension.begin());
        extension = fileBrowserLowerAscii(std::move(extension));
        if (!extension.empty()) m_extensions.push_back(std::move(extension));
    }
    m_selectedFile.clear();
    m_error.clear();
    m_entries.clear();
    m_onPick = std::move(onPick);
    navigateTo(start);
}

void FileBrowserDialog::navigateTo(const fs::path& directory) {
    std::error_code ec;
    fs::path target = directory;
    if (target.empty()) target = fs::current_path(ec);
    if (!ec && target.is_relative()) target = fs::absolute(target, ec);
    if (ec) target.clear();
    m_directory = fileBrowserExistingDirectory(std::move(target));
    m_selectedFile.clear();
    loadDirectory();
}

void FileBrowserDialog::loadDirectory() {
    m_entries.clear();
    m_error.clear();
    std::error_code ec;
    fs::directory_iterator it(m_directory, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        m_error = "Cannot open this folder: " + ec.message();
        return;
    }
    const fs::directory_iterator end;
    while (it != end) {
        const fs::directory_entry& item = *it;
        std::error_code entryEc;
        const bool directory = item.is_directory(entryEc);
        if (!entryEc && (directory || (m_mode == Mode::File && accepts(item.path())))) {
            const std::string name = FileUtils::pathToUtf8(item.path().filename());
            if (!name.empty() && name[0] != '.') m_entries.push_back({item.path(), name, directory});
        }
        it.increment(ec);
        if (ec) {
            m_error = "Some items could not be read: " + ec.message();
            break;
        }
    }
    std::sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) {
        if (a.directory != b.directory) return a.directory;
        const std::string left = fileBrowserLowerAscii(a.name);
        const std::string right = fileBrowserLowerAscii(b.name);
        if (left != right) return left < right;
        return a.name < b.name;
    });
}

bool FileBrowserDialog::accepts(const fs::path& file) const {
    if (m_extensions.empty()) return true;
    std::string extension = fileBrowserLowerAscii(FileUtils::pathToUtf8(file.extension()));
    if (!extension.empty() && extension.front() == '.') extension.erase(extension.begin());
    return std::find(m_extensions.begin(), m_extensions.end(), extension) != m_extensions.end();
}

void FileBrowserDialog::finishPick(fs::path path) {
    m_isOpen = false;
    auto onPick = std::exchange(m_onPick, nullptr);
    m_selectedFile.clear();
    m_entries.clear();
    m_error.clear();
    if (onPick) onPick(path);
}

void FileBrowserDialog::finishCancel() {
    m_isOpen = false;
    m_onPick = nullptr;
    m_selectedFile.clear();
    m_entries.clear();
    m_error.clear();
}

void FileBrowserDialog::close() {
    if (m_isOpen) finishCancel();
    else m_onPick = nullptr;
}

void FileBrowserDialog::show() {
    if (!m_isOpen) return;
    const std::string popupName = m_title + kFileBrowserPopupSuffix;
    ImGui::OpenPopup(popupName.c_str());

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    const float width = std::max(1.0f, std::min(Theme::dpi(720.0f), viewport->WorkSize.x * 0.94f));
    const float height = std::max(1.0f, std::min(Theme::dpi(500.0f), viewport->WorkSize.y * 0.9f));
    ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Always);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_Modal | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoCollapse;
    if (!EditorModal::begin(popupName.c_str(), nullptr, flags)) return;

    EditorModal::message(m_mode == Mode::Folder ? "Choose a folder, then select it." : "Choose a file, then open it.");

    const ImGuiStyle& style = ImGui::GetStyle();
    fs::path nextDirectory;
    bool pickRequested = false;

    const std::vector<FileBrowserShortcut> shortcutList = fileBrowserShortcuts();
    if (!shortcutList.empty()) {
        const float rowRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        bool first = true;
        for (const FileBrowserShortcut& shortcut : shortcutList) {
            const std::string label = std::string(shortcut.icon) + " " + shortcut.label + "##fileBrowserShortcut" + shortcut.id;
            if (!first) textfit::flowNext(textfit::buttonWidth(label.c_str()), rowRight);
            if (ImGui::Button(label.c_str())) nextDirectory = shortcut.path;
            first = false;
        }
    }
    if (!nextDirectory.empty()) navigateTo(nextDirectory);
    nextDirectory.clear();

    const fs::path parent = m_directory.parent_path();
    const bool canGoUp = !parent.empty() && parent != m_directory;
    const std::string upLabel = std::string(ICON_FA_ARROW_UP) + " Up##fileBrowserUp";
    ImGui::BeginDisabled(!canGoUp);
    if (ImGui::Button(upLabel.c_str())) nextDirectory = parent;
    ImGui::EndDisabled();
    if (!nextDirectory.empty()) navigateTo(nextDirectory);
    nextDirectory.clear();
    ImGui::SameLine();
    const float pathWidth = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    Widgets::pathDisplay("##fileBrowserPath", m_directory, Vector2(pathWidth, ImGui::GetFrameHeight()));

    const float footerY = ImGui::GetWindowHeight() - style.WindowPadding.y - ImGui::GetFrameHeight();
    const float listHeight = std::max(1.0f, footerY - style.ItemSpacing.y * 2.0f - ImGui::GetCursorPosY());
    if (ImGui::BeginChild("##fileBrowserEntries", ImVec2(0.0f, listHeight), ImGuiChildFlags_Borders)) {
        if (!m_error.empty()) {
            textfit::wrappedColored(Theme::Colors::ErrorText, m_error.c_str());
        } else if (m_entries.empty()) {
            ImGui::TextDisabled("%s", m_mode == Mode::Folder ? "No subfolders here. Select this folder to choose it." : "No matching files.");
        } else {
            const float rowHeight = std::max(ImGui::GetFrameHeight(), Theme::dpi(28.0f));
            for (size_t i = 0; i < m_entries.size(); i++) {
                const Entry& entry = m_entries[i];
                ImGui::PushID(static_cast<int>(i));
                const std::string label = std::string(fileBrowserIconFor(entry.path, entry.directory)) + "  " + entry.name;
                const bool selected = !entry.directory && m_selectedFile == entry.path;
                if (ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0.0f, rowHeight))) {
                    if (entry.directory) {
                        nextDirectory = entry.path;
                    } else {
                        m_selectedFile = entry.path;
                        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) pickRequested = true;
                    }
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    if (!nextDirectory.empty()) navigateTo(nextDirectory);

    ImGui::SetCursorPos(ImVec2(style.WindowPadding.x, footerY - style.ItemSpacing.y));
    ImGui::Separator();
    ImGui::SetCursorPosY(footerY);
    const float footerWidth = std::max(1.0f, ImGui::GetWindowWidth() - style.WindowPadding.x * 2.0f);
    const float buttonWidth = std::clamp((footerWidth - style.ItemSpacing.x) * 0.5f, 1.0f, Theme::dpi(140.0f));
    const float buttonsWidth = buttonWidth * 2.0f + style.ItemSpacing.x;
    ImGui::SetCursorPosX(style.WindowPadding.x + std::max(0.0f, footerWidth - buttonsWidth));

    const char* primaryLabel = m_mode == Mode::Folder ? ICON_FA_FOLDER_OPEN " Select Folder" : ICON_FA_FOLDER_OPEN " Open";
    const bool canPick = m_mode == Mode::Folder ? m_error.empty() : !m_selectedFile.empty();
    ImGui::BeginDisabled(!canPick);
    if (EditorModal::button(primaryLabel, "ok", ImVec2(buttonWidth, 0.0f))) pickRequested = true;
    ImGui::EndDisabled();
    ImGui::SameLine();
    bool cancel = EditorModal::button(ICON_FA_XMARK " Cancel", "cancel", ImVec2(buttonWidth, 0.0f));
    if (!cancel && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) cancel = true;

    if (cancel || pickRequested) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();

    if (cancel) {
        finishCancel();
    } else if (pickRequested) {
        finishPick(m_mode == Mode::Folder ? m_directory : m_selectedFile);
    }
}
