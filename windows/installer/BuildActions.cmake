file(SHA256 "${frontend}" frontend_hash)
file(SHA256 "${provider}" provider_hash)
file(WRITE "${output}.tmp"
    "#pragma once\ninline constexpr char FrontendHash[] = \"${frontend_hash}\";\ninline constexpr char ProviderHash[] = \"${provider_hash}\";\n")
configure_file("${output}.tmp" "${output}" COPYONLY)
# A script-only change must also rebuild the resource on Visual Studio.
file(SHA256 "${script_dir}/Maintenance.ps1" maintenance)
file(SHA256 "${script_dir}/ServiceLifecycle.ps1" lifecycle)
file(SHA256 "${script_dir}/../unattended/Manage-Unattended.ps1" manage)
file(WRITE "${rc}.tmp" "// ${maintenance} ${lifecycle} ${manage}\n101 RCDATA \"${script_dir}/Maintenance.ps1\"\n102 RCDATA \"${script_dir}/ServiceLifecycle.ps1\"\n103 RCDATA \"${script_dir}/../unattended/Manage-Unattended.ps1\"\n")
configure_file("${rc}.tmp" "${rc}" COPYONLY)