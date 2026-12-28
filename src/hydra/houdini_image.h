/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <string>

namespace HdCycles {

/* Image file formats only Houdini reads (.rat) as a file Cycles can read: a TIFF copy with the
 * same data type in a cache directory, converted with Houdini's image library the first time
 * (again when the file changes). A <UDIM> pattern converts every tile and gives the pattern of
 * the copies. Copernicus and COP images ("op:" paths, only inside Houdini) are converted again
 * when their COP node changed, named by their content. Other file names, and files that fail to
 * convert, are returned as they are. */
std::string ResolveHoudiniImage(const std::string &filename);

/* The "swrap" and "twrap" texture options of a .rat file (black, clamp, periodic or mirror;
 * Karma's texture:swrap and texture:twrap) as "s,t", read from the header, or "" for other files
 * and files without them. The TIFF copy of ResolveHoudiniImage() does not keep them. */
std::string HoudiniImageWrap(const std::string &filename);

/* Convert the op: images again on the next call, also unchanged COP nodes (time dependent ones
 * keep their version on frame changes). */
void ForgetHoudiniOpImages();

/* The .rat file or op: path a converted file is of, other names as they are. */
std::string HoudiniImageSource(const std::string &filename);

/* An op: path, or the converted file of one. */
bool IsHoudiniOpImage(const std::string &filename);

}  // namespace HdCycles
