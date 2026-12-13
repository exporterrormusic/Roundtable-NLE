/*
 * ProjectBin — Tabbed media browser panel.
 *
 * Step 16: Project Bin
 *
 * The Project Bin is the central media management panel:
 *   - Tabbed categories: All / Video / Image / Audio / Spine
 *   - Search/filter bar at top
 *   - Zoom slider for thumbnail size
 *   - Import button to add files
 *   - Double-click to load in source monitor
 *   - Drag-to-timeline or source monitor
 *
 * Layout:
 *   ┌─────────────────────────────────────────────┐
 *   │  [All] [Video] [Image] [Audio] [Spine]     │
 *   ├─────────────────────────────────────────────┤
 *   │  [🔍 Search...          ]  [Import] [-][+] │
 *   ├─────────────────────────────────────────────┤
 *   │  ┌──────┐ ┌──────┐ ┌──────┐               │
 *   │  │      │ │      │ │      │  ...           │
 *   │  │thumb │ │thumb │ │thumb │               │
 *   │  ├──────┤ ├──────┤ ├──────┤               │
 *   │  │name  │ │name  │ │name  │               │
 *   │  └──────┘ └──────┘ └──────┘               │
 *   │  ...                                       │
 *   ├─────────────────────────────────────────────┤
 *   │  Items: 42                                  │
 *   └─────────────────────────────────────────────┘
 */

#pragma once

#include "decode/ThumbnailGenerator.h"
#include "project/Project.h"   // Project::BinItem (rich bin model)

#include <QComboBox>
#include <QHeaderView>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QTabBar>
#include <QLabel>
#include <QToolButton>
#include <QTreeWidget>
#include <QWidget>

#include <atomic>
#include <shared_mutex>
#include <unordered_map>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace rt {

class ThumbnailGrid;
class ThumbnailGenerator;
class MediaDragTreeWidget;
class MediaPool;
struct ThumbnailItem;
struct VideoStreamInfo;
class MediaSourceService;
class Project;
class CommandStack;
class Timeline;
struct Resolution;

/// Bin folder info for serialization.
struct BinFolderState {
    std::string              name;
    bool                     expanded = true;
    std::vector<std::string> childKeys;
};

/// Project Bin — Premiere Pro-style media browser for the project.
class ProjectBin : public QWidget
{
    Q_OBJECT

public:
    explicit ProjectBin(QWidget* parent = nullptr);
    ~ProjectBin() override;

    // ── Configuration ───────────────────────────────────────────────────

    /// Set the ThumbnailGenerator used for thumbnail loading.
    void setThumbnailGenerator(ThumbnailGenerator* gen);

    /// Set the MediaPool for handle management.
    void setMediaPool(MediaPool* pool) noexcept;

    /// Set the shared MediaSourceService for source access.
    void setMediaSourceService(MediaSourceService* service) noexcept;

    /// Set the Project for sequence management.
    void setProject(Project* project) noexcept;

    /// Update the root tab label to the project name.
    void setProjectName(const QString& name);

    /// Set the CommandStack for undo/redo support.
    void setCommandStack(CommandStack* stack) noexcept;

    // ── Import / manage items ───────────────────────────────────────────

    /// Import files via a file dialog (opens QFileDialog).
    void importFiles();

    /// Add files to the bin programmatically.
    void addFiles(const std::vector<std::filesystem::path>& files);

    /// Add files into a specific bin (or root if targetBin is nullptr).
    void addFilesToBin(const std::vector<std::filesystem::path>& files,
                       QTreeWidgetItem* targetBin);

    /// Add files into the bin at the given breadcrumb path (root→leaf bin
    /// names; empty = root). Path-based so the icon view's open folder
    /// (m_iconBinPath) can be targeted without a tree selection/item pointer.
    void addFilesToBinPath(const std::vector<std::filesystem::path>& files,
                           const QStringList& targetBinPath);

    /// Add files into a named bin (creates the bin if it doesn't exist).
    /// If parentBinName is non-empty, the new bin is created under that parent.
    void addFilesToNamedBin(const std::vector<std::filesystem::path>& files,
                            const QString& binName,
                            const QString& parentBinName = {});

    /// Ensure automatic imports are represented in the bin exactly once.
    /// Unlike addFilesToNamedBin(), this does not create another master item
    /// when an equivalent source path is already present anywhere in the bin.
    void addMissingFilesToNamedBin(
        const std::vector<std::filesystem::path>& files,
        const QString& binName,
        const QString& parentBinName = {});

    /// Remove a specific media file from the bin.
    bool removeFile(const std::filesystem::path& filePath);

    /// Remove one exact bin item, even when other items use the same path.
    bool removeItemById(uint64_t itemId);

    /// Prompt for a replacement file for a selected bin item. The actual
    /// project-wide change is routed through mediaRelinkRequested.
    void replaceMedia(QTreeWidgetItem* selected);

    /// Rewrite every bin item backed by oldPath and refresh both views.
    /// Returns the number of bin references changed. Used for apply/undo/redo.
    int replacePathReferences(const std::filesystem::path& oldPath,
                              const std::filesystem::path& newPath);

    /// Clear all items from the bin.
    void clearAll();

    /// Force a full refresh of both list and icon views from current state.
    /// Call after project switch to ensure stale tree items are purged.
    void refreshAllViews();

    /// Create default bin folders (1_SEQUENCES, 2_AUDIO, 3_VIDEO, 4_GFX)
    /// and auto-sort existing items into them.
    void ensureDefaultBins();

    /// Refresh the sequence items in the list from the current project.
    void refreshSequences();

    /// Select all items in the bin (for Ctrl+A).
    void selectAllItems();

    /// Copy the current bin selection (sequence, media item, color matte,
    /// or bin folder) into the bin clipboard (Ctrl+C). Returns true if a
    /// copyable item was selected.
    bool copySelection();

    /// Paste the bin clipboard as a new, independent item (Ctrl+V).
    /// Sequences and generated assets (color mattes) are deep-copied;
    /// footage is duplicated as an independent reference to the same
    /// media. Returns true if something was pasted.
    bool pasteClipboard();

    /// Copy the current selection and immediately paste it — one-step
    /// "Duplicate", Premiere-style. Returns true if something was done.
    bool duplicateSelection();

    /// The bin and the timeline tabs share the same undoable edits.
    bool duplicateSequence(size_t index);
    bool renameSequence(size_t index, const QString& name);

    /// Whether the bin clipboard currently holds something pasteable.
    [[nodiscard]] bool hasClipboard() const noexcept;
    [[nodiscard]] bool hasSelection() const noexcept;

    /// Number of items in the bin.
    [[nodiscard]] int itemCount() const noexcept;

    // ── Query ───────────────────────────────────────────────────────────

    /// Get all file paths in the bin.
    [[nodiscard]] std::vector<std::filesystem::path> allFiles() const;

    /// Get files of a specific type.
    [[nodiscard]] std::vector<std::filesystem::path> filesOfType(MediaType type) const;

    /// Get the current bin folder structure (for serialization).
    [[nodiscard]] std::vector<BinFolderState> binFolderState() const;

    /// A focused sub-bin flattens the visible tree. Save its full hierarchy
    /// without rebuilding the tree or disturbing selection during a save.
    [[nodiscard]] std::vector<BinFolderState> projectFolderState() const
    {
        return m_listViewFocused ? m_rootFolderState : binFolderState();
    }

    /// Restore bin folder structure from saved state (after adding files).
    void restoreBinFolders(const std::vector<BinFolderState>& folders);

    /// Export every bin entry as a rich per-instance record (id, path,
    /// display name, label colour) — duplicates included. For v14+ save.
    [[nodiscard]] std::vector<Project::BinItem> exportBinItems() const;

    /// Rebuild the bin from rich per-instance records (v14+ load),
    /// preserving each entry's identity/name/label so footage
    /// reference-duplicates survive a save/reload, then restore folders.
    void restoreBinModel(const std::vector<Project::BinItem>& items,
                         const std::vector<BinFolderState>& folders);

    // ── Accessors ───────────────────────────────────────────────────────

    /// Get the internal thumbnail grid widget.
    [[nodiscard]] ThumbnailGrid* grid() const noexcept { return m_grid; }

    void setDualMonitorAppearance(bool active);

    /// Get the search/filter line edit.
    [[nodiscard]] QLineEdit* searchField() const noexcept { return m_searchField; }

    /// Get the zoom slider.
    [[nodiscard]] QSlider* zoomSlider() const noexcept { return m_zoomSlider; }

    /// Current active tab type.
    [[nodiscard]] MediaType activeTabType() const noexcept { return m_activeType; }

    // ── View mode ───────────────────────────────────────────────────────

    /// Whether the bin is currently showing list view or icon view.
    [[nodiscard]] bool isListView() const noexcept { return m_listView; }

    /// Create a new bin folder (shows input dialog, adds to tree).
    void createNewBin();

    /// Select and scroll to the item matching the given file path.
    void revealByPath(const QString& filePath);

    /// Refresh the thumbnail for a specific file path, re-generating from
    /// the current on-disk content.  Used when a file is overwritten in
    /// Windows Explorer while the bin is open, so the icon view updates
    /// live without requiring an app restart.
    void refreshFileThumbnail(const std::filesystem::path& filePath);

    /// Open the "New Sequence" dialog and create a sequence with chosen settings.
    void createNewSequence();

    /// Create a sequence from a dropped media file, matching its resolution/fps.
    void createSequenceFromMedia(const std::filesystem::path& filePath);

    /// Create a solid-color matte image (like Premiere Pro's Color Matte).
    /// Prompts for color and name, generates a PNG, and imports it.
    void createColorMatte();

    /// Create sequence-matched SMPTE HD bars with a stereo 1 kHz,
    /// -12 dBFS reference tone and import the lossless generated media.
    void createBarsAndTone();

    /// Whether a bin item path is a generated Color Matte asset
    /// (lives in a "Mattes" directory).
    [[nodiscard]] static bool isColorMatte(const std::filesystem::path& path);

    /// Whether a bin item is a generated Bars and Tone media asset.
    [[nodiscard]] static bool isBarsAndTone(const std::filesystem::path& path);

    /// Whether a bin item path is a synthetic Adjustment Layer entry
    /// (sentinel "<adjustments>/<name>.adj" — never an on-disk file).
    [[nodiscard]] static bool isAdjustmentLayer(const std::filesystem::path& path);

    /// Create a new Adjustment Layer bin item (Premiere-style — prompts
    /// for a name and adds it as a draggable synthetic entry).
    void createAdjustmentLayer();

    /// Re-open the color picker for an existing Color Matte and rewrite
    /// the PNG in place, refreshing the bin and every timeline instance.
    void editColorMatte(const std::filesystem::path& mattePath);

    /// Scale all clips in a sequence proportionally when resolution changes.
    static void scaleClipsToResolution(class Timeline* seq,
                                       const Resolution& from,
                                       const Resolution& to);

    // ── Size hints ──────────────────────────────────────────────────────

    QSize sizeHint() const override;

protected:
    bool eventFilter(QObject* obj, QEvent* event) override;

signals:
    void workspaceAppearanceChanged(bool active);
    /// Emitted when the user double-clicks an item to load it in the source monitor.
    void loadInSourceMonitor(const std::filesystem::path& filePath, uint64_t mediaHandle);

    /// Emitted when items are imported or removed.
    void itemCountChanged(int count);

    /// Emitted when the user double-clicks a sequence to open it.
    void sequenceOpened(size_t sequenceIndex);

    /// Emitted when a sequence is added, removed, or duplicated.
    void sequencesChanged();

    /// Emitted when sequence settings (resolution, frame rate, name) are changed.
    void sequenceSettingsChanged();

    /// Emitted when a bin media file's bytes change on disk (e.g. a
    /// Color Matte recoloured via double-click). Listeners must drop
    /// any cached decode/texture for this path and refresh.
    void mediaContentChanged(const std::filesystem::path& path);

    /// Emitted after the user chooses a replacement for a bin media item.
    /// TimelineWorkspace performs the project-wide, undoable relink.
    void mediaRelinkRequested(const QString& oldPath, const QString& newPath);

    /// Emitted when clips have been removed from (or restored to) the
    /// timeline as a side-effect of deleting/undeleting bin media.
    /// Listeners should rebuild timeline track views and flush caches.
    void timelineClipsMutated();

    /// Emitted when user wants to nest a sequence on the active timeline.
    void nestSequenceRequested(size_t sequenceIndex, const QString& sequenceName);

    /// Emitted when a project needs to be created (e.g. creating a sequence
    /// with no project open). The receiver takes ownership of the Project*.
    void projectCreated(class Project* project);

private slots:
    void onFilterChanged(int index);
    void onSearchChanged(const QString& text);
    void onZoomChanged(int value);
    void onItemDoubleClicked(int index, const std::filesystem::path& filePath);
    void onListItemDoubleClicked(QTreeWidgetItem* item, int column);
    void setListView(bool listMode);
    void onBinTabChanged(int index);
    void onBinTabCloseRequested(int index);

private:
    void promptRelinkMedia(const std::filesystem::path& oldPath,
                           const QString& displayName);
    void requestDeleteItemById(uint64_t itemId);

    // ── Drag-and-drop (extracted to ProjectBinDragDrop.cpp) ─────────────

    /// Undo state for bin edits. Items keep their identity (id, display
    /// name, label colour) so a restore re-creates them exactly instead of
    /// re-importing by path.
    struct BinSnapshot {
        std::vector<Project::BinItem> items;
        std::vector<BinFolderState> folders;
    };

    /// One entry in the bin clipboard. Recursive so a copied bin folder
    /// carries its whole subtree.
    struct ClipboardEntry {
        bool                  isBin = false;
        // ── Media item fields ──
        std::filesystem::path filePath;
        QString               displayName;
        uint32_t              labelColor = 0xFF888888;
        MediaType             type = MediaType::Unknown;
        uint64_t              mediaHandle = 0;
        /// Generated, self-contained asset (e.g. a Color Matte PNG). On
        /// paste the file is physically copied so the duplicate can be
        /// changed independently; other footage is duplicated by reference.
        bool                  generatedAsset = false;
        // ── Bin folder fields ──
        QString               binName;
        std::vector<ClipboardEntry> children;
    };
    BinSnapshot captureBinSnapshot();
    void applyBinSnapshot(const BinSnapshot& s);

    bool copySequence(size_t index);
    bool deleteSequence(size_t index);
    void queueSequenceOpen(uint64_t id);
    /// Insert a prepared sequence, or remove the sequence at index if incoming
    /// is null. Ownership moves between the project and one history entry.
    bool changeSequence(size_t index, std::unique_ptr<Timeline> incoming,
                        const std::string& description, bool open = false);

    // ── Bin clipboard helpers (ProjectBinEvents.cpp) ────────────────────

    /// Snapshot a tree item (media / bin folder) into a ClipboardEntry,
    /// recursing into bin children. Returns isBin=false with empty
    /// filePath if the item can't be captured.
    ClipboardEntry captureClipboardEntry(QTreeWidgetItem* item) const;

    /// Materialize one clipboard entry as a new independent bin item.
    /// `parentBinPath` is the destination folder ("" = bin root); copied
    /// bin folders recurse with their own path. Appends every created
    /// grid itemId, any physically copied file, and folder records (so
    /// duplicated bins reuse the persistence machinery) for undo.
    void applyClipboardEntry(const ClipboardEntry& e,
                             const QString& parentBinPath,
                             std::vector<uint64_t>& createdItemIds,
                             std::vector<std::filesystem::path>& createdFiles,
                             std::vector<BinFolderState>& createdFolders);

    bool handleDropEvent(QEvent* de);
    bool handleDragEnterEvent(QEvent* de);
    bool handleDragMoveEvent(QEvent* de);
    void handleDragLeave();

    // ── UI setup (extracted to ProjectBinUI.cpp) ────────────────────────

    void setupUI();
    void applyListSearch();
    void syncListView(const std::vector<BinFolderState>* savedFoldersOverride = nullptr);
    void syncIconView();
    /// Duration / rate / size / sample-rate columns of one list row.
    void fillMetadataColumns(QTreeWidgetItem* row, const ThumbnailItem& item,
                             const VideoStreamInfo* info);
    /// Imports probe media off the UI thread (an FFmpeg probe is 25-300 ms
    /// a file, 11 s for one broadcast .mxf); rows fill in when it lands.
    void cancelMediaRequests() noexcept;
    void flushBackgroundProbes();
    void probeInBackground(const std::filesystem::path& path);
    void onBackgroundProbeDone(const std::filesystem::path& path, uint64_t handle);

    /// Rebuild a full (unflattened) tree before per-view scoping: from live
    /// data when the tree is already full, or from m_rootFolderState to
    /// un-flatten a previously focused list view. Shared by setListView /
    /// onBinTabChanged so edits made in a tab survive an icon<->list toggle.
    void rebuildFullTree();

    /// After syncListView() builds the full tree, reparent the list widget
    /// so it shows only the children of the bin at m_iconBinPath (used when
    /// a sub-bin tab is active in list-view mode).
    void focusListViewOnBin();

    /// Open (or switch to) a tab for the given bin path.
    void openBinTab(const QStringList& binPath, const QString& name);

    // Widgets
    QComboBox*     m_filterCombo{nullptr};
    QLineEdit*     m_searchField{nullptr};
    QToolButton*   m_importBtn{nullptr};
    QToolButton*   m_btnCreateSequence{nullptr};
    QToolButton*   m_btnListView{nullptr};
    QToolButton*   m_btnIconView{nullptr};
    QSlider*       m_zoomSlider{nullptr};
    QScrollArea*   m_scrollArea{nullptr};
    ThumbnailGrid* m_grid{nullptr};
    class MediaDragTreeWidget* m_listWidget{nullptr};
    QLabel*        m_emptyLabel{nullptr};
    QLabel*        m_statusLabel{nullptr};
    QWidget*       m_iconNavBar{nullptr};
    QLabel*        m_breadcrumbLabel{nullptr};
    QTabBar*       m_binTabBar{nullptr};

    // State
    bool        m_listView{true};  // Default to list view (Premiere style)
    MediaType   m_activeType{MediaType::Unknown}; // Unknown = All
    QStringList m_iconBinPath;     // Current folder path in icon view
    MediaPool*  m_pool{nullptr};
    struct ProbePool {
        std::shared_mutex lifetime;
        MediaPool* pool{};
    };
    std::shared_ptr<ProbePool> m_probePool;
    std::unordered_map<std::filesystem::path, uint64_t> m_completedProbes;
    uint64_t    m_probeOwner{0};   ///< MediaTaskQueue owner for import probes
    MediaSourceService* m_mediaSources{nullptr};
    ThumbnailGenerator* m_generator{nullptr};
    std::unique_ptr<ThumbnailGenerator> m_ownedGenerator;  // owned if created internally
    Project*    m_project{nullptr};
    CommandStack* m_commandStack{nullptr};
    std::unique_ptr<Timeline> m_clipboardSequence; // deep copy of copied sequence for paste
    std::vector<ClipboardEntry> m_clipboardItems;  // copied media/matte/bin (non-sequence)
    QTreeWidgetItem* m_dropHighlightItem{nullptr}; // bin highlighted during drag
    QVector<QStringList> m_binTabPaths;  // bin path for each tab (empty = root)
    QVector<bool> m_binTabViewModes;     // per-tab list (true) / icon (false) preference
    std::vector<BinFolderState> m_rootFolderState; // full tree snapshot before sub-bin focus
    bool m_listViewFocused{false}; // true while m_listWidget is flattened by focusListViewOnBin()
    std::atomic<bool> m_destroying{false};
};

} // namespace rt
