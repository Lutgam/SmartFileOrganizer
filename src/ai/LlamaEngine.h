#ifndef LLAMAENGINE_H
#define LLAMAENGINE_H

#include "PromptParts.h"
#include "llama.h"
#include <QObject>
#include <QTimer>
#include <QMutex>
#include <QRecursiveMutex>
#include <QString>
#include <atomic>
#include <string>
#include <vector>

class LlamaEngine : public QObject
{
    Q_OBJECT
public:
    explicit LlamaEngine(QObject *parent = nullptr);
    ~LlamaEngine() override;

    bool loadModel(const std::string& modelPath);
    /// True once a model has loaded successfully. Stays true after the idle timer frees its
    /// memory, because the next inference reloads it. Never blocks.
    bool isModelLoaded() const { return m_modelUsable.load(std::memory_order_acquire); }

    static constexpr int kMaxNewTokensDefault = 128;
    static constexpr int kMaxNewTokensSemanticRetriever = 150;
    static constexpr int kMaxNewTokensSuggestTagsJson = 600;

    std::string generateResponse(const std::string &prompt, int maxNewTokens = kMaxNewTokensDefault);
    std::string suggestTags(const std::string& filename,
                            const std::string& content,
                            const std::string& rejectedTagsCsv = "",
                            const std::string& existingTags = "",
                            bool contentReadable = true,
                            const std::string& fileExt = "",
                            bool pdfMetadataOnly = false,
                            const std::string& correctionExamples = "");
    void setCancelFlag(std::atomic<bool>* flag) { m_cancelFlag = flag; } // Link to UI cancel flag
    void setOutputLanguage(const QString &lang);

    /// Raw model output of the most recent suggestTags call, captured before the
    /// sanitizer runs. Used by the eval runner to measure JSON validity at the source.
    QString lastRawSuggestTagsOutput() const;

private:
    friend struct InferenceGuard;
    bool loadModelImpl(const std::string &modelPath);
    void unloadModel();
    void freeModel(); ///< caller holds m_mutex
    bool ensureModelLoaded();
    void stopIdleTimerAsync();
    void startIdleTimerAsync();

    /// Serialized with `m_mutex` / `InferenceGuard`; safe to call from worker threads (never use BlockingQueuedConnection).
    /// When grammarGbnf is non-null, decoding is constrained so the output can
    /// only be a string matched by the grammar (e.g. guaranteed-valid JSON).
    std::string generateResponseImpl(const SfPrompt::Parts &prompt, int maxNewTokens,
                                     const char *grammarGbnf = nullptr);
    /// Chat-template control tokens around the two turns. Control-token strings inside a turn
    /// stay plain text, so a file cannot open a turn of its own.
    std::vector<llama_token> tokenizePrompt(const SfPrompt::Parts &prompt) const;
    /// \a fixedSummary is set when the file has no readable text (see suggestTags).
    std::string suggestTagsImpl(const SfPrompt::FileText &file,
                                const std::string &rejectedTagsCsv,
                                const std::string &existingTags,
                                const std::string &fileExt,
                                const std::string &fixedSummary,
                                bool en);

    QTimer* idleTimer = nullptr;
    std::string m_modelPath;
    std::atomic<bool> m_modelUsable{false};
    int m_activeInferences = 0;
    mutable QRecursiveMutex m_mutex;

    struct llama_model* model = nullptr;
    struct llama_context* ctx = nullptr;
    std::atomic<bool>* m_cancelFlag = nullptr; // Points to MainWindow's flag (not owned)
    QString m_lastRawSuggestTags;

    /// Separate from m_mutex, which is held for a whole inference and would stall the UI.
    mutable QMutex m_languageMutex;
    QString m_currentLanguage = QStringLiteral("zh_TW");
};

#endif // LLAMAENGINE_H
