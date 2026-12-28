#pragma once

#include "box_base.h"

// a folder's box.def; name and explanations in the tags that fit `language` best
BoxDef parse_box_def_file(const fs::path& path, const std::string& language);
