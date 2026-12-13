#pragma once

#include <QStringList>

class QTemporaryDir;

namespace rt::character_download {

/// Validate the staged outfit and each downloaded stance before replacing
/// individual model assets. Files outside the manifest remain untouched.
bool activate(QTemporaryDir& stage, const QString& outfitPath, const QStringList& files);

}
