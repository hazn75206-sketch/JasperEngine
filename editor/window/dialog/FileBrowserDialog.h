// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace jasperengine::editor {

    class FileBrowserDialog {
    public:
        using Callback = std::function<void(const std::filesystem::path&)>;

        void openFolder(const std::filesystem::path& start, const std::string& title, Callback onPick);
        void openFile(const std::filesystem::path& start, const std::string& title, std::vector<std::string> extensions, Callback onPick);
        void show();
        bool isOpen() const { return m_isOpen; }
        void close();

    private:
        enum class Mode { Folder, File };

        struct Entry {
            std::filesystem::path path;
            std::string name;
            bool directory = false;
        };

        bool m_isOpen = false;
        Mode m_mode = Mode::Folder;
        std::string m_title;
        std::vector<std::string> m_extensions;
        std::filesystem::path m_directory;
        std::filesystem::path m_selectedFile;
        std::vector<Entry> m_entries;
        std::string m_error;
        Callback m_onPick;

        void begin(Mode mode, const std::filesystem::path& start, const std::string& title, std::vector<std::string> extensions, Callback onPick);
        void navigateTo(const std::filesystem::path& directory);
        void loadDirectory();
        bool accepts(const std::filesystem::path& file) const;
        void finishPick(std::filesystem::path path);
        void finishCancel();
    };

}
