#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QStringList>
#include <functional>
#include <set>

class QTemporaryDir;

namespace rt::character_download {

struct Catalog {
    QMap<QString, QString> names;  // Roundtable outfit ID -> label
    QMap<QString, QString> nkas;   // Roundtable outfit ID -> NKAS ID
    std::set<QString> recent;
};

Catalog catalog(const QJsonObject& nkas, const QJsonArray& recent,
                const QJsonArray& legacyDirs, const QJsonArray& legacyNames);
int mergeCharacters(QJsonObject& characters, const Catalog& sources);
QString nkasId(const QString& localId);

// The browser supplies its bounded request queue. A missing optional stance
// is distinguished from a transport failure by the HTTP status.
using Response = std::function<void(int, QByteArray)>;
using Fetch = std::function<void(const QString&, Response)>;
using Progress = std::function<void(int, int)>;
void fetchNkas(const QString& id, const QString& assets, const QString& target,
               Fetch fetch, Progress progress, std::function<void(bool)> done);
bool installed(const QString& target);

/// Validate the staged outfit and each downloaded stance before replacing
/// individual model assets. Files outside the manifest remain untouched.
bool activate(QTemporaryDir& stage, const QString& outfitPath, const QStringList& files);

}
