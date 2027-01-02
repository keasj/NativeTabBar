#pragma once

#include "SharedTextBuffer.h"
#include <array>
#include <string>
#include <vector>

namespace native_tabbar {

class TabState final {
public:
    static constexpr size_t kMaximumTabs = 255;
    static constexpr size_t kMaximumClosedTabs = 255;
    class PathSnapshot {
    public:
        PathSnapshot() noexcept;
        ~PathSnapshot();
        PathSnapshot(const PathSnapshot&) noexcept;
        PathSnapshot& operator=(const PathSnapshot&) noexcept;
        PathSnapshot(PathSnapshot&&) noexcept;
        PathSnapshot& operator=(PathSnapshot&&) noexcept;
        size_t size() const { return count_; }
        bool empty() const { return count_ == 0; }
        std::wstring_view operator[](size_t index) const { return paths_[index].View(); }
        const SharedTextBuffer<wchar_t>& OwnedPath(size_t index) const { return paths_[index]; }
        std::wstring_view front() const { return (*this)[0]; }
        std::wstring_view back() const { return (*this)[count_ - 1]; }
        class Iterator {
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = std::wstring_view;
            using difference_type = std::ptrdiff_t;
            using pointer = void;
            using reference = std::wstring_view;
            explicit Iterator(const SharedTextBuffer<wchar_t>* entry) : entry_(entry) {}
            reference operator*() const { return entry_->View(); }
            Iterator& operator++() { ++entry_; return *this; }
            Iterator operator++(int) { auto previous = *this; ++entry_; return previous; }
            bool operator==(Iterator other) const { return entry_ == other.entry_; }
            bool operator!=(Iterator other) const { return !(*this == other); }
        private:
            const SharedTextBuffer<wchar_t>* entry_;
        };
        Iterator begin() const { return Iterator(paths_.data()); }
        Iterator end() const { return Iterator(paths_.data() + count_); }
        void clear() { Erase(0, count_); }
        template<class Paths> bool operator==(const Paths& other) const {
            if (count_ != other.size()) return false;
            for (size_t i = 0; i < count_; ++i) if ((*this)[i] != other[i]) return false;
            return true;
        }
        template<class Paths> bool operator!=(const Paths& other) const { return !(*this == other); }
        bool Append(std::wstring_view path);
        void Erase(size_t first, size_t last);
    private:
        friend class TabState;
        void Insert(size_t index, SharedTextBuffer<wchar_t> path);
        std::array<SharedTextBuffer<wchar_t>, kMaximumClosedTabs> paths_;
        size_t count_ = 0;
    };
    struct HistoryIndices {
        std::array<size_t, kMaximumClosedTabs> values{};
        size_t count = 0;
        size_t* begin() { return values.data(); }
        size_t* end() { return begin() + count; }
        bool empty() const { return !count; }
        size_t size() const { return count; }
        size_t front() const { return values[0]; }
        size_t& operator[](size_t index) { return values[index]; }
    };
    bool Load();
#ifdef NATIVE_TABBAR_TESTS
    std::wstring ExportRestoreState() const;
    std::string ExportStartupResponse() const;
#endif
    bool ImportRestoreState(std::wstring_view value);
    bool Save();
    bool SaveImportedRecovery();
    void MarkSavePending() {
        dirty_ = true;
        pendingLastGroup_ = closedPaths_.empty() ? 0 : closedPositions_[closedPaths_.size() - 1].group;
    }
    void AcceptSaveResult(TabState&& completed, bool newer, bool recovered = false);
    bool ExportStartupResponse(SharedTextBuffer<char>& response) const;
    static bool DecodeStartupResponse(std::string_view response, SharedTextBuffer<wchar_t>& result);
    void RollbackTo(TabState previous);
#ifdef NATIVE_TABBAR_TESTS
    using TestReplaceFile = bool (*)(const wchar_t*, const wchar_t*, unsigned long);
    static void SetTestReplaceFile(TestReplaceFile replace);
#endif
    bool ExportTabList(const wchar_t* filePath) const;
    enum class ImportLimit { None, File, Restore, Protected };
    bool ImportTabList(const wchar_t* filePath, ImportLimit* limit = nullptr);
    // Preserve the current writer generation and closed history when an import finishes.
    void ApplyImportedPaths(TabState&& imported) {
        paths_ = std::move(imported.paths_);
        activeIndex_ = imported.activeIndex_;
        dirty_ = true;
    }
    bool ExportTabList(const std::wstring& path) const { return ExportTabList(path.c_str()); }
    bool ImportTabList(const std::wstring& path) { return ImportTabList(path.c_str()); }
    void BlockSaving() { saveBlocked_ = true; }
    bool IsSaveBlocked() const { return saveBlocked_; }
    bool NeedsSave() const { return dirty_; }
    bool AddOrActivate(std::wstring_view path);
    bool AddNew(const std::wstring& path);
    // For folders supplied by Explorer or the Shell folder picker.
    bool AddObservedLocation(std::wstring_view path);
    bool UpdateActiveLocation(std::wstring_view path, bool rememberPrevious = false);
    // Only for folder locations already observed through Explorer's Shell view.
    bool UpdateObservedLocation(std::wstring_view path, bool rememberPrevious = false);
    HistoryIndices LastClosedBatchIndices() const;
    bool SetActiveIndex(size_t index);
    bool RemoveAt(size_t index);
    bool RemoveRange(size_t first, size_t last);
    bool DuplicateAt(size_t index);
    bool Move(size_t from, size_t to);
    bool ReopenClosed(size_t index);
    const PathSnapshot& ClosedPaths() const { return closedPaths_; }
    bool HasClosedTabs() const { return !closedPaths_.empty(); }
    const PathSnapshot& Paths() const { return paths_; }
    size_t ActiveIndex() const { return activeIndex_; }

private:
    bool SaveCore(bool recovery);
    bool LoadSnapshot(std::wstring_view text, bool validateLocations, std::wstring_view generation);
    bool UpdateLocation(std::wstring_view path, bool rememberPrevious, bool validateFolder);
    bool SnapshotText(SharedTextBuffer<wchar_t>& snapshot, size_t firstClosed = 0) const;
    size_t NextClosedBatch(size_t firstClosed) const;
    bool EstimateHistoryStart(size_t& firstClosed) const;
    bool PrepareProtectedSnapshot(SharedTextBuffer<wchar_t>& snapshotProtected, size_t& firstClosed) const;
    PathSnapshot paths_;
    PathSnapshot closedPaths_;
    struct ClosedPosition { size_t index; size_t group; };
    // Only the first closedPaths_.size() entries are live.
    std::array<ClosedPosition, kMaximumClosedTabs> closedPositions_{};
    bool RememberClosedRange(size_t first, size_t last);
    size_t pendingLastGroup_ = 0; // Do not reuse a submitted group while its save is in flight.
    size_t activeIndex_ = 0;
    SharedTextBuffer<wchar_t> generation_;
    bool saveBlocked_ = false;
    mutable bool dirty_ = false;
    // Recovery baseline for the first commit after legacy/helper restore.
    SharedTextBuffer<wchar_t> committedSnapshot_;
    bool useInitialBaseline_ = true;
};

} // namespace native_tabbar
