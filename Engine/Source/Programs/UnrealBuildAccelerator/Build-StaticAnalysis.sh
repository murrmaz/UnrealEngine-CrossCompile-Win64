#!/bin/bash -f
# Copyright Epic Games, Inc. All Rights Reserved.
# Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

project_dir=$(cd -- "$(dirname -- "$0")" && pwd)

engine_root=$(cd -- "${project_dir}/../../../.." && pwd)
project_argument=()
if [[ ! -f "${engine_root}/Engine/Build/BatchFiles/RunUBT.sh" ]]; then
	if [[ -z "${UBA_ENGINE_ROOT:-}" ]]; then
		echo "UBA_ENGINE_ROOT must be set to the directory that contains Engine/" >&2
		exit 1
	fi
	engine_root=${UBA_ENGINE_ROOT}
	project_argument=(-Project="${project_dir}/Uba.uproject")
fi

run_ubt="${engine_root}/Engine/Build/BatchFiles/RunUBT.sh"
if [[ ! -f "${run_ubt}" ]]; then
	echo "${run_ubt} not found" >&2
	exit 1
fi

config=${1:-Development}

case "$(uname -s)" in
	Darwin) platform=Mac ;;
	Linux) platform=Linux ;;
	*)
		echo "$(uname -s) is not supported, use Build-StaticAnalysis.bat on Windows" >&2
		exit 1
		;;
esac

echo "=== Building Targets ==="

bash "${run_ubt}" "${project_argument[@]}" -NoUba -NoUbaLocal -NoSNDBS -NoXGE -NoVFS -StaticAnalyzer=Clang \
	-Target="UbaAgent $platform $config" \
	-Target="UbaCli $platform $config" \
	-Target="UbaDetours $platform $config" \
	-Target="UbaHost $platform $config" \
	-Target="UbaVisualizer $platform $config" \
	-Target="UbaCacheService $platform $config" \
	-Target="UbaObjTool $platform $config" \
	-Target="UbaTest $platform $config" || exit $?

echo "=== Done ==="
