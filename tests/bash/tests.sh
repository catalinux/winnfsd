#!/usr/bin/env bash
set -e
SCRIPTPATH="$(cd "$(dirname "$0")" && pwd -P)"
"$SCRIPTPATH/connectathon.sh"
"$SCRIPTPATH/git.sh"
"$SCRIPTPATH/composer.sh"
