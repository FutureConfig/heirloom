// Heirloom's version, set here and nowhere else. app.rc puts it in the exe's
// version resource, the app shows it, build.cmd names the release zip after it,
// and the updater reads it back out of a downloaded exe to be sure the file is
// the release it claims to be. (app.manifest carries a copy: a manifest cannot
// include this file.)
#ifndef HEIRLOOM_VERSION_H
#define HEIRLOOM_VERSION_H

#define HEIRLOOM_VERSION_MAJOR 0
#define HEIRLOOM_VERSION_MINOR 2
#define HEIRLOOM_VERSION_PATCH 0
#define HEIRLOOM_VERSION "0.2.0"
#define HEIRLOOM_VERSION_FULL "0.2.0.0"   // the version resource's four-part form

#endif
