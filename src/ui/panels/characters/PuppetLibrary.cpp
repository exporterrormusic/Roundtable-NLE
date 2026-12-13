/*
 * PuppetLibrary.cpp — on-disk model for PNG puppet characters.
 */

#include "panels/characters/PuppetLibrary.h"
#include "panels/library/LibraryImport.h"
#include "LibraryFiles.h"

#include <QDir>
#include <QSaveFile>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

#include <spdlog/spdlog.h>

namespace rt {
namespace puppetlib {

namespace {
constexpr const char* kRootDir      = "assets/png_characters";
constexpr const char* kManifestName = "puppet.json";

bool validFolder(const QString& folder)
{
    return library::validLeaf(folder) && folder.compare(".recovery", Qt::CaseInsensitive) != 0;
}

bool validVariant(const QString& variant)
{
    for (const auto& part : variant.split('/'))
        if (!library::validLeaf(part)) return false;
    return true;
}
} // namespace

const std::array<const char*, kFaceCount>& faceKeys()
{
    static const std::array<const char*, kFaceCount> k = {
        "closed_open", "closed_closed", "open_open", "open_closed"
    };
    return k;
}

const std::array<QString, kFaceCount>& faceLabels()
{
    static const std::array<QString, kFaceCount> k = {
        QStringLiteral("Mouth closed / Eyes open  (resting)"),
        QStringLiteral("Mouth closed / Eyes closed  (blink)"),
        QStringLiteral("Mouth open / Eyes open  (talking)"),
        QStringLiteral("Mouth open / Eyes closed  (talk + blink)")
    };
    return k;
}

QString puppetsRootDir()
{
    return QString::fromLatin1(kRootDir);
}

QString manifestPath(const QString& folderName)
{
    return puppetsRootDir() + QStringLiteral("/") + folderName +
           QStringLiteral("/") + QString::fromLatin1(kManifestName);
}

QStringList listPuppetFolders()
{
    QStringList out;
    QDir root(puppetsRootDir());
    if (!root.exists()) return out;
    const QFileInfoList dirs =
        root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase);
    for (const QFileInfo& d : dirs) {
        if (validFolder(d.fileName()) && QFile::exists(manifestPath(d.fileName())))
            out << d.fileName();
    }
    return out;
}

bool load(const QString& folderName, PuppetManifest& out)
{
    if (!validFolder(folderName)) return false;
    QFile f(manifestPath(folderName));
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray data = f.readAll();
    f.close();

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        spdlog::warn("PuppetLibrary: invalid manifest for '{}': {}",
                     folderName.toStdString(), err.errorString().toStdString());
        return false;
    }

    const QJsonObject root = doc.object();
    out = PuppetManifest{};
    out.folderName  = folderName;
    out.displayName = root.value(QStringLiteral("name")).toString(folderName);

    const QJsonObject variants = root.value(QStringLiteral("variants")).toObject();
    // Preserve creation order when present, else fall back to JSON key order.
    QStringList order;
    const QJsonArray orderArr = root.value(QStringLiteral("variantOrder")).toArray();
    for (const auto& v : orderArr) order << v.toString();
    for (const QString& key : variants.keys())
        if (!order.contains(key)) order << key;

    for (const QString& vName : order) {
        if (!variants.contains(vName)) continue;
        const QJsonObject vobj = variants.value(vName).toObject();
        PuppetVariant variant;
        for (int i = 0; i < kFaceCount; ++i)
            variant.faces[static_cast<size_t>(i)] =
                vobj.value(QString::fromLatin1(faceKeys()[static_cast<size_t>(i)])).toString();
        out.variants.insert(vName, variant);
        out.variantOrder << vName;
    }

    return !out.variantOrder.isEmpty();
}

bool save(const PuppetManifest& m)
{
    const auto path = manifestPath(m.folderName);
    if (!validFolder(m.folderName) || m.variantOrder.isEmpty() ||
        !library::safeAssetPath(puppetsRootDir(), path) ||
        !QDir().mkpath(QFileInfo(path).absolutePath())) return false;

    QJsonObject root;
    root.insert(QStringLiteral("name"), m.displayName);

    QJsonArray orderArr;
    for (const QString& v : m.variantOrder) orderArr.append(v);
    root.insert(QStringLiteral("variantOrder"), orderArr);

    QJsonObject variants;
    for (const QString& vName : m.variantOrder) {
        const auto it = m.variants.constFind(vName);
        if (it == m.variants.constEnd() || !validVariant(vName)) return false;
        QJsonObject vobj;
        for (int i = 0; i < kFaceCount; ++i)
            vobj.insert(QString::fromLatin1(faceKeys()[static_cast<size_t>(i)]),
                        it->faces[static_cast<size_t>(i)]);
        variants.insert(vName, vobj);
    }
    root.insert(QStringLiteral("variants"), variants);

    QSaveFile f(path);
    f.setDirectWriteFallback(false);
    if (!f.open(QIODevice::WriteOnly)) {
        spdlog::warn("PuppetLibrary: cannot write manifest for '{}'",
                     m.folderName.toStdString());
        return false;
    }
    const auto bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (f.write(bytes) != bytes.size() || !f.commit()) {
        spdlog::warn("PuppetLibrary: cannot write manifest for '{}'",
                     m.folderName.toStdString());
        return false;
    }
    emit library::changes().filesChanged({QFileInfo(path).absoluteFilePath()});
    return true;
}

bool remove(const QString& folderName)
{
    if (!validFolder(folderName)) return false;
    const auto folder = QDir(puppetsRootDir()).absoluteFilePath(folderName);
    if (!QFileInfo(manifestPath(folderName)).isFile()) return false;
    const auto error = library::recoverableRemove(puppetsRootDir(), {folder});
    if (!error.isEmpty()) {
        spdlog::warn("PuppetLibrary: {}", error.toStdString());
        return false;
    }
    emit library::changes().filesChanged({folder});
    return true;
}

bool removeVariants(const QString& folderName, const QStringList& variants)
{
    PuppetManifest m;
    if (variants.isEmpty() || !load(folderName, m)) return false;
    for (const auto& variant : variants) {
        if (!m.variants.remove(variant)) return false;
        m.variantOrder.removeAll(variant);
    }
    // A renamed variant's key no longer identifies its image folder.
    // Never derive recursive deletion paths from manifest keys.
    return m.variantOrder.isEmpty() ? remove(folderName) : save(m);
}

bool removeVariant(const QString& folderName, const QString& variant)
{
    return removeVariants(folderName, {variant});
}

bool renameVariantKey(const QString& folderName, const QString& oldKey,
                      const QString& newKey)
{
    if (folderName.isEmpty() || oldKey.isEmpty() || newKey.isEmpty()) return false;
    if (oldKey == newKey) return true;

    PuppetManifest m;
    if (!load(folderName, m)) return false;
    if (!m.variants.contains(oldKey)) return false;
    if (m.variants.contains(newKey))  return false;  // collision

    // Re-key ONLY — do NOT move image folders.  Face paths in the manifest are
    // explicit per-face and every consumer reads them directly, so the on-disk
    // folder name need not match the key.  (Moving directories here was fragile:
    // e.g. renaming an outfit re-keys "Dress" -> "Dress/Dress", whose move is a
    // dir-into-its-own-subdir no-op that left the manifest pointing at a path
    // with no files → blank thumbnails/images.)  Keeping the existing paths is
    // always safe; newly added faces simply get written under the new key.
    PuppetVariant var = m.variants.value(oldKey);
    const int idx = m.variantOrder.indexOf(oldKey);
    m.variants.remove(oldKey);
    m.variants.insert(newKey, var);
    if (idx >= 0) m.variantOrder[idx] = newKey;
    else          m.variantOrder << newKey;

    return save(m);
}

QString makeVariantKey(const QString& outfit, const QString& action)
{
    return outfit + QStringLiteral("/") + action;
}

void splitVariantKey(const QString& key, QString& outfit, QString& action)
{
    const int bar = key.indexOf(QLatin1Char('/'));
    if (bar < 0) {
        outfit = QStringLiteral("Default");
        action = key;
    } else {
        outfit = key.left(bar);
        action = key.mid(bar + 1);
    }
}

QStringList listOutfits(const PuppetManifest& m)
{
    QStringList out;
    for (const QString& key : m.variantOrder) {
        QString o, a;
        splitVariantKey(key, o, a);
        if (!out.contains(o)) out << o;
    }
    return out;
}

QStringList listActions(const PuppetManifest& m, const QString& outfit)
{
    QStringList out;
    for (const QString& key : m.variantOrder) {
        QString o, a;
        splitVariantKey(key, o, a);
        if (o == outfit) out << a;
    }
    return out;
}

QString resolveVariantKey(const PuppetManifest& m, const QString& outfit,
                          const QString& action)
{
    for (const QString& key : m.variantOrder) {
        QString o, a;
        splitVariantKey(key, o, a);
        if (o == outfit && a == action) return key;
    }
    return {};
}

QString sanitizeFolderName(const QString& displayName)
{
    QString s = displayName.trimmed();
    s.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9 _\\-]")), QString());
    s.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral("_"));
    if (s.isEmpty()) s = QStringLiteral("Puppet");
    return s;
}

QString importFaceImage(const QString& folderName, const QString& variant,
                        int faceIndex, const QString& sourcePngPath)
{
    if (!validFolder(folderName) || !validVariant(variant) || sourcePngPath.isEmpty())
        return {};
    if (faceIndex < 0 || faceIndex >= kFaceCount)
        return {};

    const QString destDir = puppetsRootDir() + QStringLiteral("/") + folderName +
                            QStringLiteral("/") + variant;
    // The chooser also supports JPEG and WebP. Keep the real format and
    // verify that Qt recognizes the file as an image before staging it.
    const auto format = QImageReader::imageFormat(sourcePngPath).toLower();
    if (format.isEmpty()) return {};
    const QString destRel = destDir + QStringLiteral("/") +
                            QString::fromLatin1(faceKeys()[static_cast<size_t>(faceIndex)]) +
                            QStringLiteral(".") + QString::fromLatin1(format);
    if (!library::safeAssetPath(puppetsRootDir(), destRel)) return {};

    // The manifest is the commit point. An old face may still be used by
    // another variant or clip, or needed if a later face import fails.
    const auto result = library::importFile(sourcePngPath, destRel, library::Collision::KeepBoth);
    if (!result.changed() && result.status != library::ImportStatus::AlreadyHere) {
        spdlog::warn("PuppetLibrary: {}", result.error.toStdString());
        return {};
    }
    return QDir::current().relativeFilePath(result.path);
}

} // namespace puppetlib
} // namespace rt
