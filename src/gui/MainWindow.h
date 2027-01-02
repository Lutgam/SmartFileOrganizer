#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QCheckBox>
#include <QComboBox>
#include <QFutureWatcher>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QList>
#include <QGroupBox>
#include <QMenu>
#include <QPair>
#include <QPushButton>
#include <QSplitter>
#include <QTextEdit>
#include <QThreadPool>
#include <QToolBar>
#include <QTreeView>
#include <QTreeWidget>
#include <QtConcurrent>

#include <QFileSystemModel>
#include <QSortFilterProxyModel>
#include <QFileInfo>
#include <QDir>
#include <QFileSystemWatcher>
#include <QTabWidget>
#include <QTableWidget>
#include <QStringList>
#include <QSet>
#include <QMutex>
#include <QTime>
#include <QTimer>
#include <QElapsedTimer>
#include <QVector>
#include <QHash>
#include <QMap>
#include <QJsonObject>
#include <QJsonArray>
#include <QQueue>
#include <QProgressBar>
#include <QPropertyAnimation>
#include <QScrollArea>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "../ai/LlamaEngine.h"
#include "../ai/EmbeddingEngine.h"
#include "../core/AutoRuleEngine.h"
#include "../core/TagManager.h"
#include "../core/DrawerCategoryLut.h"

/// Result of a single-file LLM analysis job; `workspaceEpochAtSubmit` is captured on the UI thread when the
/// future is submitted so stale completions after a workspace switch can be discarded without touching disk.
struct SfAnalysisOutcome {
    std::string raw;
    quint64 workspaceEpochAtSubmit = 0;
    QString filePath;
    QString contentHash;        ///< SHA-256 taken on the worker; empty if the file cannot be read
    bool hashOnly = false;      ///< first step: the file was hashed, the model has not run yet
    bool forceReanalyze = false;
    bool lowConfidence = false; ///< classified from filename or metadata only
    bool cancelled = false;
};

/// File content decoded for the preview panel.
struct SfPreviewContent {
    quint64 request = 0;
    QImage image;
    QString text;
};

/// Tagged files that were renamed or moved outside the app.
struct SfRelinkResult {
    QList<QPair<QString, QString>> moves; // (old path, new path)
    quint64 workspaceEpochAtSubmit = 0;
};

struct SemanticSearchWorkerResult {
    QList<QString> pickedAbsolutePaths;
    QMap<int, QString> idToPathSnapshot;
    QSet<QString> validWorkspacePathsSnapshot;
    QString rawLlmText;
    /// Epoch captured when the search was started (UI thread); mismatched handlers must drop results silently.
    quint64 workspaceEpochAtSubmit = 0;
    /// Embedding-based search (vector index over the whole workspace).
    bool usedEmbeddings = false;
    int searchedFileCount = 0;
    QHash<QString, QVector<float>> newEmbeddings; // key: SHA-1 of the embedded text
    QSet<QString> embeddingKeysInUse;
    bool embeddingModelUnusable = false;
    bool chatModelUnusable = false;
};

struct TagClusterWorkerResult {
    QHash<QString, QString> newAiTagToDrawerKey;
    /// Drawer of every file, keyed by its set of tags. Empty without an embedding model.
    QHash<QString, QString> tagSetToDrawer;
    /// The closest drawers for the same keys, best first, to choose from before archiving.
    QHash<QString, QStringList> tagSetToSuggestions;
    quint64 workspaceEpochAtSubmit = 0;
};

/// Standalone full-workspace duplicate scan (size pre-filter, then SHA-256).
struct RedundancyScanResult {
    QMap<QString, QSet<QString>> hashGroups;  // sha256 -> paths (groups of >= 2)
    QMap<QString, QSet<QString>> nameGroups;  // filename -> paths with differing content
    int scannedFiles = 0;
    int hashedFiles = 0;
    quint64 workspaceEpochAtSubmit = 0;
};

class QStackedWidget;

class WorkspaceFilterProxyModel : public QSortFilterProxyModel {
    Q_OBJECT
public:
    QString m_workspaceRoot;
    QString m_workspaceParent;

    explicit WorkspaceFilterProxyModel(QObject *parent = nullptr) : QSortFilterProxyModel(parent) {}

    void setWorkspace(const QString &path) {
        m_workspaceRoot = QDir::cleanPath(path);
        m_workspaceParent = QFileInfo(m_workspaceRoot).path();
        invalidateFilter();
    }

protected:
    bool filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const override {
        QFileSystemModel *fsModel = qobject_cast<QFileSystemModel *>(sourceModel());
        if (!fsModel || m_workspaceRoot.isEmpty()) return true;

        const QString parentPath = QDir::cleanPath(fsModel->filePath(sourceParent));

        // If listing is under the workspace parent, only allow the workspace itself.
        // (A drive root is its own parent and needs no filtering.)
        if (parentPath == m_workspaceParent && m_workspaceParent != m_workspaceRoot) {
            const QModelIndex index = fsModel->index(sourceRow, 0, sourceParent);
            const QString itemPath = QDir::cleanPath(fsModel->filePath(index));
            return itemPath == m_workspaceRoot;
        }
        return true;
    }
};

class GraphWidget;
class SettingsPanel;
class BusyChip;
class AiTagDropTreeWidget;

class QPlainTextEdit;
class QTimer;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

    void logToUI(const QString &msg, int msgType = 0);
    void updateSystemLogTabTitle();

private slots:
    void openFolder();
    void scanFiles();
    void filterFiles();
    void showFileContextMenu(const QPoint &pos);
    void onFileSelected(QListWidgetItem *item);
    void onTagSelected(QListWidgetItem *item);
    void onAiTagTreeItemClicked(QTreeWidgetItem *item, int column);

    void executePhysicalArchive();
    void undoLastPhysicalArchive();
    void onDirectoryChanged(const QString &path);
    void openSettings();

    void goBack();
    void goForward();
    void goHome();
    void onSortChanged(int index);

    void executeSingleAnalysis();
    void runSingleFileAnalysisForPath(const QString &absPath);
    void cancelAnalysis();
    void onAnalysisFinished();

    void removeGlobalTag();

    void onHeroOmniboxReturnPressed();
    void onHeroSearchModeChanged();
    void syncAiTagHierarchyFromTree();
    void loadColdArchiveYearsSetting();

    void onBackgroundScanProgress();
    void onBackgroundScanFinished();
    void onStartAnalysisClicked();
    void generateTagFoldersWithAI();
    void onTagFolderClustersFinished();
    void onBackgroundAutoAnalyzeDebounce();

    void onWorkspaceClearAiCache();
    void onWorkspaceClearHashCache();
    void onWorkspaceFactoryReset();

    void onHeroOmniboxTextChanged(const QString &text);
    void onSemanticSearchFinished();
    void onAssignForceCategoryClicked();
    void onAiTagCorrectionClicked();
    void onClearCorrectionLogsClicked();
    void onCorrectionLogSelectAllClicked();
    void onCorrectionLogDeselectAllClicked();
    void onDeleteSelectedCorrectionLogsClicked();
    void onSettingsPanelApplied();
    void onFileAnalysisFinished(const QString &filePath);

signals:
    void fileAnalysisFinished(const QString &filePath);

private:
    friend class AiTagDropTreeWidget;
    friend class AppDriver; // tests/AppDriver.h
    enum class FileListMode { PhysicalFolder, VirtualTag, SemanticResults };

    // ===== Layout =====
    QSplitter *mainSplitter = nullptr;
    QTabWidget *m_mainTabWidget = nullptr;
    QWidget *m_workspaceTab = nullptr;
    QWidget *m_settingsTab = nullptr;
    SettingsPanel *m_settingsPanel = nullptr;
    QWidget *m_graphTab = nullptr;
    QWidget *m_taskCenterTab = nullptr;
    QWidget *m_systemLogTab = nullptr;
    QWidget *m_correctionLogTab = nullptr;
    QTableWidget *m_correctionLogTable = nullptr;
    QPushButton *m_btnCorrectionLogSelectAll = nullptr;
    QPushButton *m_btnCorrectionLogDeselectAll = nullptr;
    QPushButton *m_btnDeleteSelectedCorrectionLogs = nullptr;
    QPushButton *m_btnClearCorrectionLogs = nullptr;
    GraphWidget *m_graphWidget = nullptr;

    QWidget *m_workspaceTopBar = nullptr;
    QLineEdit *m_heroOmnibox = nullptr;
    QComboBox *m_cmbSearchMode = nullptr;
    QPushButton *m_btnSemanticSearch = nullptr;
    BusyChip *m_heroSearchBusyChip = nullptr;
    QTimer *m_heroSemanticSpinTimer = nullptr;
    int m_heroSemanticSpinPhase = 0;

    void updateAllTexts();
    void runHeroSemanticSearchQuery();
    void clearSemanticSearchFilter();
    void disableSemanticOverlays();
    void refreshSemanticGlobalBanner();
    void populateSemanticResultFiles();
    void reloadCurrentFileListPanel();
    void updateFloatingQueueMonitor();
    void repositionFloatingQueueMonitor();
    void onSaveSemanticResultsAsAiCategory();
    void applyTagClusterDrawerUi_commit(const TagClusterWorkerResult &result);
    void loadAiUiDrawerAssignments();
    void saveAiUiDrawerAssignments() const;
    QString aiUiDrawerStorePath() const;
    QString categoriesConfigPath() const;
    void reloadCategoriesConfigFromWorkspace();
    void syncGraphWidgetFilterContext();
    void rebuildForceCategoryCombo();
    void setHeroSemanticBusy(bool busy);

    QWidget *tagsPanel = nullptr;
    QLabel *lblTagLibraryTitle = nullptr;
    QTabWidget *m_tagTabWidget = nullptr;
    QPushButton *m_btnStartAnalysis = nullptr;
    QListWidget *m_systemTagListWidget = nullptr;
    QTreeWidget *m_aiTagTreeWidget = nullptr;

    // Column 2: Folders + navigation under title
    QWidget *foldersPanel = nullptr;
    QLabel *lblFolderTreeTitle = nullptr;
    QTreeView *folderTree = nullptr;
    QPushButton *m_btnWorkspacePicker = nullptr;
    QFileSystemModel *folderModel = nullptr;
    WorkspaceFilterProxyModel *proxyModel = nullptr;
    QPushButton *btnBack = nullptr;
    QPushButton *btnForward = nullptr;
    QPushButton *btnHome = nullptr;

    // Column 3: Files
    QWidget *filesPanel = nullptr;
    QLabel *lblFileListTitle = nullptr;
    QLabel *lblCurrentTarget = nullptr;
    QWidget *m_fileListTargetSlot = nullptr;
    QLabel *m_semanticGlobalBanner = nullptr;
    QPushButton *m_btnSaveSemanticResultsAsCategory = nullptr;
    QWidget *m_bgQueueFloatingMonitor = nullptr;
    QLabel *m_bgQueueFloatingMonitorLabel = nullptr;
    QLabel *lblBackgroundStatus = nullptr;
    QPushButton *m_btnRestartBackgroundAnalyze = nullptr;
    bool m_showRestartBackgroundPrompt = false;
    bool m_simpleModeEnabled = false;
    QPushButton *m_btnModeToggle = nullptr;
    QWidget *m_simpleModeBar = nullptr;
    QPushButton *m_btnSimpleFolderPicker = nullptr;
    QPushButton *m_btnSimpleAnalyze = nullptr;
    QLabel *m_simpleModeHint = nullptr;

    void applySimpleMode(bool enable);
    void loadSimpleModeFromSettings();
    void showEmptyStatePage();
    void hideEmptyStatePage();
    void showFirstRunCard();
    void updateNextStepHint();

    QWidget *m_emptyStatePage = nullptr;
    QWidget *m_firstRunCard = nullptr;
    QLabel *m_nextStepHint = nullptr;

    QComboBox *cmbSort = nullptr;
    QComboBox *cmbTagFilter = nullptr;
    QListWidget *fileList = nullptr;
    QWidget *m_batchSelectionBar = nullptr;
    QLabel *m_batchSelectionLabel = nullptr;
    QPushButton *m_btnBatchAnalyzeSelected = nullptr;
    QPushButton *m_btnBatchArchiveSelected = nullptr;
    /// Index 0: file list; index 1: global semantic search progress placeholder.
    QStackedWidget *m_fileListPageStack = nullptr;
    QPushButton *btnLoadMore = nullptr;
    QPushButton *btnLoadAll = nullptr;
    QWidget *m_fileListProgressPanel = nullptr;

    // Column 4: Preview & Controls
    QWidget *previewPanel = nullptr;
    QLabel *lblPreviewTitle = nullptr;
    QTextEdit *m_previewPersonalTagsHeader = nullptr;
    QLabel *lblPreviewImage = nullptr;
    QScrollArea *m_previewTextScroll = nullptr;
    QStackedWidget *m_previewBodyStack = nullptr;
    QTextEdit *txtPreviewText = nullptr;
    QTabWidget *m_previewInsightTabWidget = nullptr;
    QWidget *m_previewAiSuggestTab = nullptr;
    QWidget *m_previewAiSummaryTab = nullptr;
    QTextEdit *m_aiSuggestionsView = nullptr;
    QWidget *m_statusRow = nullptr;
    BusyChip *m_statusBusyChip = nullptr;
    QLabel *lblStatus = nullptr;
    QTextEdit *m_aiSummaryEdit = nullptr;
    QPushButton *btnBatchAnalyze = nullptr;
    QPushButton *btnStopBatchAnalyze = nullptr;
    QPushButton *m_btnPauseBatchAnalyze = nullptr;
    /// Pause between files: the in-flight inference finishes, the queue holds.
    bool m_batchPaused = false;
    QElapsedTimer m_batchEtaTimer;
    void setBatchPaused(bool paused);
    /// Auto-pause batch analysis on battery power (opt-in setting); fires at most
    /// once per batch so a manual resume is respected.
    QTimer *m_batteryCheckTimer = nullptr;
    bool m_batteryPauseFiredThisBatch = false;
    void ensureBatteryCheckTimer();
    QProgressBar *batchProgressBar = nullptr;
    QLabel *lblBatchStatus = nullptr;
    QTabWidget *m_previewTabWidget = nullptr;
    QWidget *m_previewTagTab = nullptr;
    QWidget *m_previewOpsTab = nullptr;

    QTabWidget *m_taskCenterInnerTabs = nullptr;
    QSplitter *m_taskCenterSplitter = nullptr;
    QLabel *m_taskCenterStatusLabel = nullptr;
    QProgressBar *m_taskCenterBatchProgress = nullptr;
    QTextEdit *m_backgroundLogEdit = nullptr;
    QPlainTextEdit *m_demoConsoleLog = nullptr;
    bool m_logTabNeedsAttention = false;
    QTimer *m_summaryTypewriterTimer = nullptr;
    QString m_summaryTypewriterFull;
    QString m_summaryTypewriterFilePath;
    int m_summaryTypewriterIndex = 0;
    QTreeWidget *m_taskCenterRedundancyTree = nullptr;
    QPushButton *m_taskCenterCleanBtn = nullptr;
    QPushButton *m_btnRedundancyScan = nullptr;
    QFutureWatcher<RedundancyScanResult> *m_redundancyScanWatcher = nullptr;
    void runStandaloneRedundancyScan();
    QPushButton *m_btnAutoRules = nullptr;
    void openAutoRulesDialog();
    void applyAutoRules(const QVector<SfAutoRule> &rules, QWidget *dialogParent);

    /// Task Center: cumulative redundancy (never cleared on new background batches until user cleans).
    QMap<QString, QSet<QString>> m_persistRedundancyHash;
    QMap<QString, QSet<QString>> m_persistRedundancyName;
    int m_tcAccumFilesAnalyzed = 0;
    int m_tcAccumTagAdds = 0;

    QPushButton *btnAnalyzeFile = nullptr;
    QPushButton *btnCancelAnalysis = nullptr;
    QComboBox *m_cmbForceCategory = nullptr;
    QPushButton *m_btnAssignForceCategory = nullptr;
    QPushButton *m_btnAiTagCorrect = nullptr;
    QPushButton *btnAutoMergeTags = nullptr;
    QPushButton *btnPhysicalArchive = nullptr;
    QPushButton *btnUndoPhysicalArchive = nullptr;
    QLabel *m_lblPhysicalArchiveWarning = nullptr;
    // Tabbed UI: no duplicate/graph buttons in Tab 1 preview panel
    // Tag management + file operations are now in m_previewTabWidget

    QCheckBox *chkRecursive = nullptr;

    QString rootPath;
    QString currentPath;

    TagManager tagManager;
    LlamaEngine *m_llamaEngine = nullptr;

    /// Dedicated embedding model + persisted vector index for semantic search.
    EmbeddingEngine *m_embeddingEngine = nullptr;
    QHash<QString, QVector<float>> m_embeddingByHash; // SHA-1 of embedded text → L2-normalized vector
    bool m_embeddingIndexLoaded = false;
    bool m_embeddingModelUnusable = false;
    /// Files the engine could not process; skipped by automatic runs until the next manual start.
    QSet<QString> m_engineFailedPaths;
    QString embeddingIndexFilePath() const;
    void loadEmbeddingIndexFromDisk();
    void saveEmbeddingIndexToDisk() const;

    QFutureWatcher<SfAnalysisOutcome> *watcher = nullptr;
    QFutureWatcher<TagClusterWorkerResult> *m_consolidateWatcher = nullptr;
    QFutureWatcher<SemanticSearchWorkerResult> *m_semanticSearchWatcher = nullptr;
    QFutureWatcher<bool> *modelLoadWatcher = nullptr;
    QFutureWatcher<void> *initialScanWatcher = nullptr;
    QFutureWatcher<SfPreviewContent> *m_previewWatcher = nullptr;
    QFutureWatcher<SfRelinkResult> *m_relinkWatcher = nullptr;
    /// Hashing and decoding of files. Separate from the global pool, which can be limited to
    /// one thread and busy with the model for minutes.
    QThreadPool m_fileIoPool;

    bool m_isConsolidatingTags = false;
    std::atomic<bool> cancelFlag{false};
    std::atomic<int> backgroundScanProgress{0};
    /// Incremented on primary workspace / root-folder switches; async completions must match or be dropped.
    std::atomic<uint64_t> m_workspaceEpoch{0};

    mutable QMutex tagMutex;

    FileListMode fileListMode = FileListMode::PhysicalFolder;
    QString activeVirtualTag;
    QHash<QString, QString> m_aiSummaryByPath;

    bool m_semanticFilterActive = false;
    QSet<QString> m_semanticVisiblePaths;
    QStringList m_semanticPickedPaths;
    QString m_semanticLockedQuery;
    QSet<QString> m_semanticValidWorkspacePaths;
    QMap<int, QString> m_semanticSearchIdToPath;
    QHash<QString, QString> m_aiTagToDrawerKey;
    QHash<QString, QString> m_tagSetToDrawer;
    QHash<QString, QStringList> m_tagSetToSuggestions;
    QSet<QString> m_userAssignedTags; ///< tags the user dragged into a drawer
    bool m_tagClusterSilent = false;
    QTimer *m_drawerClassifyTimer = nullptr;
    QTimer *m_embeddingIdleTimer = nullptr;
    void startTagClusterJob(bool silent);
    /// Frees the embedding model after three idle minutes, like the chat model.
    void restartEmbeddingIdleTimer();
    /// Re-sorts tags and files into drawers shortly after analysis has finished.
    void scheduleDrawerClassification();
    void classifyBeforeArchiving(const QStringList &files);
    QString archiveFolderForFile(const QString &path) const;
    QStringList suggestedDrawersForFile(const QString &path) const;
    /// The user's own decision for one file. Comes before every automatic one.
    void assignDrawerToFile(const QString &path, const QString &drawer);
    SfDrawerCategoryLut m_categoryLut;
    /// While true, directory debounce must not refresh the file list (avoids racing semantic-search UI).
    bool m_semanticSearchUiApplying = false;
    /// After a full list rebuild, re-select this absolute path once it appears (paged loads).
    QString m_fileListReselectPendingPath;

    // ===== Batch AI analysis queue =====
    QQueue<QString> m_analysisQueue;
    int m_totalBatchSize = 0;
    bool m_isBatchMode = false;
    QString m_currentAnalyzingFile;
    QMap<QString, QJsonObject> m_pendingResults;
    QPropertyAnimation *m_batchProgressAnim = nullptr;

    /// SHA-256 (hex) → last successful analysis JSON { summary, tags[] } for duplicate-file fast path.
    QHash<QString, QJsonObject> m_analysisByContentHash;
    QMap<QString, QSet<QString>> m_batchHashToPaths;
    QMap<QString, QSet<QString>> m_batchNameConflictPaths;
    int m_batchCompletedCount = 0;
    int m_folderReportAiTagAdds = 0;
    int m_activeAnalysisWorkers = 0;
    bool m_batchTriggeredByBackgroundAuto = false;
    bool m_isSingleFileBatchMode = false;
    /// `m_workspaceEpoch` when the current batch began; used to reject stale `flushPendingBatchResults`.
    quint64 m_batchFlushWorkspaceEpoch = 0;
    /// Immediate parent folder name for the file currently processed in batch (status label).
    QString m_backgroundAnalyzeFolderLabel;
    QString m_pendingPrioritySingleFile;
    /// Shown in lblCurrentTarget after folder-tree prepend (cleared when batch ends).
    QString m_priorityFolderBannerPath;
    bool m_bgAutoAnalyzeEnabled = false;
    QTimer *m_bgAutoAnalyzeDebounce = nullptr;
    int m_bgAnalyzeQueueRetries = 0;
    bool m_systemFileBypassEnabled = true;
    int m_coldArchiveYears = 0;
    quint64 m_manualAnalysisPrepEpoch = 0;
    /// Paths that must skip cold-archive short-circuit (prepend / folder prepend).
    QSet<QString> m_coldArchiveBypassPaths;
    /// Single-file re-analyze: skip O(1) / hash / summary cache until LLM run starts.
    QSet<QString> m_forceReanalyzePaths;
    /// Files analyzed with <50 chars of real content (classification guessed from
    /// filename/metadata); shown with a low-confidence marker in the summary panel.
    QSet<QString> m_lowConfidencePaths;
    bool m_isAnalysisRunning = false;
    int m_aiConcurrencyLimit = 2;
    bool m_o1CacheBypassEnabled = true;
    bool m_timeScheduleEnabled = false;
    QTime m_scheduleStartTime = QTime(2, 0);
    QTime m_scheduleEndTime = QTime(6, 0);
    QTimer *m_scheduleRetryTimer = nullptr;

    void startBatchAnalysis();
    void startBatchAnalysis(const QStringList &explicitPaths);
    void startAnalysisQueue(const QStringList &paths, bool backgroundAuto = false, bool singleFileMode = false);
    void processNextInQueue();
    void analyzeFileForPath(const QString &absPath,
                            bool forceColdArchiveBypass = false,
                            bool forceReanalyze = false);
    void analyzeHashedFile(const QString &fp, const QString &contentHash, bool force);
    void showAnalysisWorkStarted(const QString &fp);
    bool analysisAborted(quint64 flightEpoch) const; ///< callable from worker threads
    /// All later calls of processNextInQueue() share one timer, so the queue never advances twice.
    void scheduleNextInQueue(int delayMs);
    QTimer *m_nextInQueueTimer = nullptr;
    void clearAnalysisCacheForReanalysis(const QString &absPath);
    bool tryO1AnalysisCacheBypass(const QString &absPath);
    void advanceBatchAfterInstantCacheResult(const QString &absPath);
    void rebuildTaskCenterRedundancyFromMetadata();
    void flushPendingBatchResults();
    void showFolderAnalysisReport();
    void persistAnalysisResultForFile(const QString &filePath,
                                      const QJsonObject &obj,
                                      const QString &contentHashHex = QString());
    void refreshFileListRowForPath(const QString &filePath);
    void tryFinalizeBatchAnalysis();
    QString formatBatchAnalyzingStatusLine() const;
    void applyCachedAnalysisForHashHit(const QString &fp, const QJsonObject &cached, const QString &contentHashHex);
    void beginBatchAnalysisUi();
    void lockUI();
    void unlockUI();
    void syncFolderNavigationLockState();
    void loadBackgroundAutoAnalyzeSetting();
    void loadAnalysisPreferencesSettings();
    void applyAnalysisConcurrencyLimit(int limit);
    bool isWithinAnalysisSchedule() const;
    void scheduleBackgroundAnalysisRetry();

    void watchDirectoryRecursively(const QString &rootPath);
    void applyFilesystemWatchPolicy();
    void ensureRecursiveWatchCoversWorkspace();
    void primeAnalysisCacheFromDisk(const QString &sha256Hex);
    void purgeStaleAiCacheAfterMetadataLoad();
    void restorePersistedAnalysisUiState();
    QMap<QString, QSet<QString>> collectSameBaseNameDifferentHashGroups() const;

    void recordBatchPathForContentHash(const QString &hashHex, const QString &filePath);
    void noteSameNameDifferentHashConflicts(const QString &filePath, const QString &hashHex);
    void updateBackgroundStatusLabel();
    void appendTaskCenterLog(const QString &text);
    void installDemoConsoleLogHandler();
    void loadCorrectionLogs();
    void setAllCorrectionLogRowsChecked(bool checked);
    std::vector<TagRejectedLogEntry> selectedCorrectionLogEntries() const;
    /// Newest preview request; older ones are skipped or dropped.
    std::atomic<quint64> m_previewRequest{0};
    QString m_previewPath;       ///< file shown or being loaded
    bool m_previewLoaded = false;
    void onPreviewLoaded();
    void dropPendingPreview();
    void showPreviewText(const QString &text);
    void showAiSummaryForFile(const QString &filePath, const QString &summary, bool typewriter = true);
    void stopSummaryTypewriter();
    void refreshSearchHighlightOnFileList();
    QString currentLocalSearchHighlightQuery() const;
    QString highlightTextAsHtml(const QString &plain, const QString &query) const;
    void mergeTaskCenterRedundancyBatch(int batchFilesAnalyzed,
                                        int batchNewTagAdds,
                                        const QMap<QString, QSet<QString>> &hashGroups,
                                        const QMap<QString, QSet<QString>> &nameGroups);
    void refreshTaskCenterRedundancyTreeUi();
    void pruneTaskCenterPersistentRedundancy(const QStringList &removedPaths);
    void onTaskCenterCleanClicked();
    void syncBatchProgressBars();
    void applyDualTrackBatchProgressVisibility();
    void refreshCurrentAnalysisTargetUi();
    void syncBatchAnalyzeButtonLabel();

    void startAnalysisSpinnerForPath(const QString &absPath);
    void stopAnalysisSpinner();
    void tickAnalysisSpinner();
    void refreshFileAndFolderAnalysisIndicators();
    void ensureAnalysisIndicatorTimer();
    bool reselectFileInList(const QString &absPath);
    void snapshotFileListSelectionForListRebuild();
    void tryRestoreFileListSelectionAfterBatchPaint(int totalPendingCount);
    void syncPreviewBusySpinner();
    void clearAnalysisWorkFlagsAndSyncUi();

    void onFileSelectionChanged();
    void executeBatchArchiveForSelectedFiles();

    QTimer *m_analysisSpinTimer = nullptr;
    int m_analysisSpinPhase = 0;
    /// True from enqueue of LLM work until watcher completion (covers Preparing / disk read before isRunning()).
    bool m_analysisUiWorkActive = false;
    QString elideStatusLine(const QString &fullText, int pixelBudget) const;

    void prependSingleFileToAnalysisQueueFront(const QString &absPath);
    void enqueuePriorityAnalyzeForFileIfNeeded(const QString &absPath);
    void prependUnanalyzedFromFolderToAnalysisQueue(const QString &folderAbs);
    void prioritizeAnalysisPaths(QStringList &paths, const QString &focusFolderAbs);

    void collectUnanalyzedPathsFromWorkspace(int maxFiles, QStringList *out);
    void haltInFlightAnalysisWork();
    void updateStartAnalysisButtonUi();
    void startWorkspaceAnalysisQueue(const QStringList &paths);
    bool trySystemBypassPreset(const QFileInfo &fi, QString *summaryOut, QStringList *tagsOut) const;
    bool tryColdArchiveBypass(const QFileInfo &fi, bool forceLlm, QString *summaryOut, QStringList *tagsOut) const;
    void applyColdArchiveAnalysis(const QString &fp, const QString &summary, const QStringList &tags);
    void applyPresetBypassAnalysis(const QString &fp, const QString &summary, const QStringList &tags);

    std::vector<QString> m_pendingFilesToDisplay;
    int m_currentLoadedCount = 0;
    static constexpr int BATCH_SIZE = 200;

    QVector<QString> navHistory;
    int navIndex = -1;

    /// Undo stack for physical archive runs; each entry is one run's
    /// (newPath, oldPath) move list, newest last. Depth capped.
    QVector<QList<QPair<QString, QString>>> m_archiveUndoStack;
    static constexpr int kArchiveUndoDepth = 10;
    void pushArchiveUndoBatch(const QList<QPair<QString, QString>> &batch);
    /// Crash-safe move journal: written before each file move, deleted after the
    /// transaction commits; offered for rollback on next workspace open.
    QString archiveJournalAbsPath() const;
    /// Journals, moves and re-tags one file. Never overwrites; false if the file stayed put.
    bool moveFileWithJournal(const QString &from, const QString &to);
    void reportUnmovedFiles(const QStringList &paths);
    void archiveFilesWithDialog(const QStringList &filesToMove);
    void clearArchiveJournalFile();
    void recoverPendingArchiveJournal();

    QFileSystemWatcher *m_dirWatcher = nullptr;
    QTimer *m_dirDebounceTimer = nullptr;
    QString m_lastDirChangePath;
    QSet<QString> m_recursiveWatchPaths;
    /// One-shot per workspace: warn the user when the OS watch limit degrades live monitoring.
    bool m_watchDegradedNotified = false;
    void notifyWatchDegradedOnce(int failedCount);
    /// Re-attach tags to files renamed/moved outside the app by matching content hashes.
    /// Hashes on a worker thread; onRelinkFinished() applies the result.
    void relinkOrphanedTagsByContentHash();
    void onRelinkFinished();
    bool m_relinkActive = false; ///< analysis waits for it, to reuse the results of moved files
    bool m_relinkAgain = false;
    quint64 m_relinkEpoch = 0;

    // Graph is embedded as Tab 3 (no standalone window)

    QString currentFilePath() const;

    void setupFourColumnLayout();
    void wirePreviewControlSignals();
    void setupContextMenus();

    void bumpWorkspaceEpochAndPurgeStaleAsyncWork();
    void mapsHomeFixAndSetRoot(const QString &dir);
    void refreshWorkspacePickerTitle();
    void setFolderTreeCurrentPath(const QString &absDir);
    void pushHistory(const QString &path);
    void navigateToFolder(const QString &path, bool pushToHistory);
    void syncNavigationButtons();

    void scanPhysicalFolder();
    void populateVirtualTagFiles(const QString &tag);
    void renderFileListBatch(int count);
    void sortFileList();

    void updateTagList();
    void updateTagListCountsOnly();
    void applyTagSelectionData(const QString &userRoleData);
    void syncTagFilterFromTagList();
    void syncTagListFromTagFilter();
    void setUiBusy(bool busy);

    void updatePreviewForFile(const QString &absPath);
    void updateTagDisplayForFile(const QString &absPath);

    QString historicalTagsString() const;
    std::vector<QString> sanitizeAiTags(const QString &raw) const;
    QStringList getFastPathTags(const QString &filename);

    bool isAnalyzableFile(const QFileInfo &fi) const;

    /// Solid analysis badge only when we have a persisted summary that is non-empty and not an LLM error echo.
    bool pathHasUsableAnalysisSummary(const QString &absPath) const;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
};

#endif // MAINWINDOW_H
