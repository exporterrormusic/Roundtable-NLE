#include "panels/characters/CharacterDownload.h"
#include "LibraryFiles.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QUrl>
#include <memory>

namespace rt::character_download {
namespace {

const QRegularExpression localPattern(QStringLiteral("^c[0-9]{2,6}(?:_[0-9]{2})?\\z"));
const QRegularExpression remotePattern(QStringLiteral("^c[0-9]{2,6}_[0-9]{2}\\z"));

QString localId(const QString& remote)
{
    if (!remotePattern.match(remote).hasMatch()) return {};
    if (remote.endsWith("_00")) return remote.chopped(3);
    // Roundtable reserves outfit_01 for the original Rapi. Keep the offset
    // for future costumes too, so the next one cannot replace Classic Vacation.
    if (remote.startsWith("c010_")) {
        const int number = remote.right(2).toInt();
        if (number == 99) return {};
        return QString("c010_%1").arg(number + 1, 2, 10, QChar('0'));
    }
    return remote;
}

} // namespace

QString nkasId(const QString& id)
{
    if (!localPattern.match(id).hasMatch() || id.endsWith("_00")) return {};
    // The two legacy Diesel outfits have conflicting texture numbers.
    if (id == "c072_01" || id == "c072_02" || id == "c010_01") return {};
    if (id.startsWith("c010_"))
        return QString("c010_%1").arg(id.right(2).toInt() - 1, 2, 10, QChar('0'));
    return id.contains('_') ? id : id + "_00";
}

Catalog catalog(const QJsonObject& nkas, const QJsonArray& recent,
                const QJsonArray& legacyDirs, const QJsonArray& legacyNames)
{
    Catalog result;
    for (const auto& row : legacyDirs) {
        const auto item = row.toObject();
        const auto id = item.value("name").toString();
        if (item.value("type") == "dir" && localPattern.match(id).hasMatch())
            result.names.insert(id, id);
    }
    for (const auto& row : legacyNames) {
        const auto item = row.toObject();
        const auto id = item.value("id").toString();
        const auto name = item.value("name").toString().trimmed();
        if (localPattern.match(id).hasMatch() && !name.isEmpty()
            && (legacyDirs.isEmpty() || result.names.contains(id)))
            result.names.insert(id, name);
    }
    for (auto it = nkas.begin(); it != nkas.end(); ++it) {
        const auto id = localId(it.key());
        const auto name = it.value().toString().trimmed();
        if (id.isEmpty() || name.isEmpty() || nkasId(id) != it.key()) continue;
        result.nkas.insert(id, it.key());
        if (result.names.value(id, id) == id) result.names.insert(id, name);
    }
    for (const auto& row : recent) {
        const auto id = localId(row.toString());
        if (result.nkas.contains(id)) result.recent.insert(id);
    }
    return result;
}

int mergeCharacters(QJsonObject& characters, const Catalog& sources)
{
    int added = 0;
    // Sorted keys put each base before its outfits. Retain local labels,
    // custom metadata, and folder identities even when remote labels change.
    for (auto it = sources.names.begin(); it != sources.names.end(); ++it) {
        const auto base = it.key().section('_', 0, 0);
        const bool variant = base != it.key();
        const auto key = variant ? "outfit_" + it.key().right(2) : QString("default");
        auto character = characters.value(base).toObject();
        if (character.isEmpty()) {
            if (variant) continue;
            character["category"] = base.startsWith("c9") && base.size() >= 5 ? "NPC" : "Character";
            character["has_mouth_animation"] = true;
            character["name"] = it.value();
        }
        auto outfits = character.value("outfits").toObject();
        if (outfits.contains(key)) continue;
        outfits[key] = QJsonObject{{"display_name", variant ? it.value() : character.value("name").toString()},
                                   {"variants", QJsonArray{"default", "aim", "cover"}}};
        character["outfits"] = outfits;
        characters[base] = character;
        ++added;
    }
    return added;
}

namespace {

// Every request owns this job until its callback returns. The initial three
// atlas requests may add page and skeleton requests in any order.
struct OutfitJob : std::enable_shared_from_this<OutfitJob> {
    explicit OutfitJob(const QString& assets)
        : stage(QDir(assets).filePath(".roundtable-nkas-XXXXXX")) {}

    QTemporaryDir stage;
    QString target;
    QStringList files;
    Fetch fetch;
    Progress progress;
    std::function<void(bool)> done;
    int total = 3;
    int completed = 0;
    bool failed = false;

    void finish(bool ok)
    {
        failed |= !ok;
        ++completed;
        if (progress) progress(completed, total);
        if (completed == total) done(!failed && activate(stage, target, files));
    }

    bool save(const QString& relative, const QByteArray& data)
    {
        QFile file(stage.filePath(relative));
        if (data.isEmpty() || !file.open(QIODevice::WriteOnly | QIODevice::NewOnly)
            || file.write(data) != data.size() || !file.flush()) return false;
        files.append(relative);
        return true;
    }

    void requestPose(const QString& id, const QString& pose)
    {
        const bool idle = pose == "idle";
        const auto folder = idle ? QString() : pose + "/";
        const auto stem = idle ? id : id.chopped(3) + "_" + pose + id.right(3);
        const auto url = "https://nkas-l2d.pages.dev/characters/" + id + "/" + pose + "/";
        fetch(url + stem + ".atlas", [self = shared_from_this(), idle, folder, stem, url]
              (int status, QByteArray data) {
            if (!idle && status == 404) return self->finish(true);
            if (status != 200 || !self->stage.isValid()
                || !QDir(self->stage.path()).mkpath(folder.isEmpty() ? "." : folder)
                || !self->save(folder + stem + ".atlas", data))
                return self->finish(false);

            QStringList parts;
            bool page = true;
            for (const auto& raw : data.split('\n')) {
                const auto line = QString::fromUtf8(raw).trimmed();
                if (line.isEmpty()) { page = true; continue; }
                if (!page) continue;
                if (!library::validLeaf(line) || !line.endsWith(".png", Qt::CaseInsensitive)
                    || parts.contains(line, Qt::CaseInsensitive) || parts.size() >= 64)
                    return self->finish(false);
                parts.append(line);
                page = false;
            }
            if (parts.isEmpty()) return self->finish(false);
            parts.prepend(stem + ".skel");
            self->total += static_cast<int>(parts.size());
            for (const auto& part : parts) {
                self->fetch(url + QString::fromLatin1(QUrl::toPercentEncoding(part)),
                    [self, relative = folder + part](int code, QByteArray bytes) {
                        // Binary Spine 4.1 starts with an eight-byte hash and a
                        // length-prefixed version. Reject HTML and wrong runtimes.
                        const bool skeleton = relative.endsWith(".skel");
                        self->finish(code == 200 && (!skeleton || bytes.mid(9, 4) == "4.1.")
                                     && self->save(relative, bytes));
                    });
            }
            self->finish(true);
        });
    }
};

} // namespace

void fetchNkas(const QString& id, const QString& assets, const QString& target,
               Fetch fetch, Progress progress, std::function<void(bool)> done)
{
    if (!remotePattern.match(id).hasMatch() || !QDir().mkpath(assets)) return done(false);
    auto job = std::make_shared<OutfitJob>(assets);
    job->target = target;
    job->fetch = std::move(fetch);
    job->progress = std::move(progress);
    job->done = std::move(done);
    for (const auto* pose : {"idle", "aim", "cover"}) job->requestPose(id, pose);
}

} // namespace rt::character_download
