#!/bin/bash
set -euo pipefail

if [ $# -ne 1 ]; then
    echo Usage: $0 my_new_plugin
    echo ... where my_new_plugin is the name of the plugin you want to create
    exit 1
fi

pluginName=$1

# The template and the new plugin both live beside this script, whatever the caller's directory.
cd "$(dirname "$0")"
if [ -e "$pluginName" ]; then
    echo "$(pwd)/$pluginName already exists" >&2
    exit 1
fi

echo Copying template...
cp -R template_plugin "$pluginName"
# The template's README documents the template itself, not the new plugin.
rm -f "$pluginName/README.md"

echo Renaming files/directories...
mv "$pluginName/include/sysio/template_plugin" "$pluginName/include/sysio/$pluginName"
for file in `find "$pluginName" -type f -name '*template_plugin*'`; do mv "$file" `sed s/template_plugin/$pluginName/g <<< "$file"`; done;

echo Renaming in files...
for file in `find "$pluginName" -type f`; do sed -i.bak -e "s/template_plugin/$pluginName/g" "$file" && rm "$file.bak"; done

echo "Done! $(pwd)/$pluginName is ready. Don't forget to add it to CMakeLists.txt!"
