#ifndef DRAWERCATEGORYLUT_H
#define DRAWERCATEGORYLUT_H

#include <QMap>
#include <QString>
#include <QStringList>

/// Workspace-driven drawer LUT loaded from categories_config.json.
class SfDrawerCategoryLut {
public:
    static SfDrawerCategoryLut builtinDefault();
    static SfDrawerCategoryLut loadFromFile(const QString &absolutePath);
    static bool writeDefaultToFile(const QString &absolutePath);

    QStringList drawerKeys() const;
    const QMap<QString, QStringList> &keywordMap() const { return m_keywordsByDrawer; }

    QString matchText(const QString &text) const;
    /// One drawer for a file with these tags: each tag is matched on its own, then the
    /// first drawer in drawerKeys() order wins. Misc only if no tag matched.
    QString primaryDrawer(const QStringList &tags) const;
    QString normalizeDrawerKey(const QString &raw) const;
    bool isSyntheticDrawerFolderTag(const QString &tag) const;
    /// True if \a tag, with or without "[AI] ", is the name of a drawer. Stored as an AI tag it
    /// would count as the user's own assignment, so the model must never produce one.
    bool isDrawerName(const QString &tag) const;

private:
    QStringList m_drawerOrder;
    QMap<QString, QStringList> m_keywordsByDrawer;

    void rebuildDrawerOrderFromKeys();
};

void sfSetActiveDrawerCategoryLut(const SfDrawerCategoryLut &lut);
SfDrawerCategoryLut sfActiveDrawerCategoryLut();

#endif // DRAWERCATEGORYLUT_H
