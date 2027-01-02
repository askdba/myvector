/*
   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.
*/
#ifndef MYVECTOR_VERSION_H
#define MYVECTOR_VERSION_H

/* The MyVector release this source belongs to: the newest release in
 * CHANGELOG.md, which is the git tag without its "v" (and without "-rcN").
 * Change it in the commit that adds the release's heading to CHANGELOG.md,
 * together with "version" in src/component_src/myvector.json.
 * scripts/check-version.sh (CI, and the release workflow against the tag)
 * fails when the three disagree.
 *
 * MYVECTOR_VERSION is the component's "mysql.component.version" metadata.
 * The plugin descriptor holds two bytes only, major and minor: MySQL shows
 * them as PLUGIN_VERSION in INFORMATION_SCHEMA.PLUGINS ("1.26"). */
#define MYVECTOR_VERSION "1.26.12.1"
#define MYVECTOR_VERSION_MAJOR 1
#define MYVECTOR_VERSION_MINOR 26

#endif  // MYVECTOR_VERSION_H
