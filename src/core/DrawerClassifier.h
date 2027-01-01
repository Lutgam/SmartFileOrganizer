#ifndef DRAWERCLASSIFIER_H
#define DRAWERCLASSIFIER_H

#include "DrawerCategoryLut.h"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>

/// Chooses the drawer whose meaning is closest to a file's tags, using sentence embeddings.
/// The keyword table decides by substring ("CNN" contains "c", "符號互動論" contains "互動");
/// here keywords and a short description only describe what a drawer is about.
class DrawerClassifier
{
public:
    /// Returns an L2-normalized vector, or an empty one on failure.
    using Embed = std::function<QVector<float>(const QString &)>;

    DrawerClassifier(const SfDrawerCategoryLut &lut, Embed embed);

    /// Embeds the drawer descriptions (several seconds). Returns false if it fails or
    /// \a cancelled returns true.
    bool build(const std::function<bool()> &cancelled = {});

    /// Serialized result of build(). restore() accepts it only for the same categories and
    /// the same \a modelId.
    QByteArray save(const QString &modelId) const;
    bool restore(const QByteArray &data, const QString &modelId);

    const QStringList &drawers() const { return m_drawers; }

    /// Similarity of the tags to each entry of drawers(). Pass tags in the order the model
    /// produced them. Empty when there is nothing to classify.
    QVector<float> scores(const QStringList &tags) const;

    /// Name of the best drawer for scores(), or the misc drawer when nothing fits.
    QString bestDrawer(const QVector<float> &scores) const;

private:
    QByteArray fingerprint(const QString &modelId) const;
    QVector<float> centered(const QVector<float> &v) const;

    Embed m_embed;
    QStringList m_drawers;
    QVector<QStringList> m_keywords;
    QVector<QVector<float>> m_prototypes;
    QVector<float> m_center;
};

#endif // DRAWERCLASSIFIER_H
