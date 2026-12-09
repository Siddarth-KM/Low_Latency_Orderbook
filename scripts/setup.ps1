# Installs the native Windows toolchain. Safe to re-run: installed packages are skipped.
$ErrorActionPreference = 'Stop'

function Install-Package {
    param([string]$Id, [string]$Override)
    winget list --id $Id -e --disable-interactivity --accept-source-agreements | Out-Null
    if ($LASTEXITCODE -eq 0) { Write-Output "[skip] $Id already installed"; return }

    Write-Output "[install] $Id"
    $wingetArgs = @('install', '--id', $Id, '-e', '--disable-interactivity',
                    '--accept-source-agreements', '--accept-package-agreements')
    if ($Override) { $wingetArgs += @('--override', $Override) }
    winget @wingetArgs
    # 3010 = installed, reboot recommended
    if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3010) {
        throw "winget failed for $Id (exit $LASTEXITCODE)"
    }
}

# Clang on Windows uses the MSVC headers/libs and the Windows SDK.
$vcArgs = '--quiet --wait --norestart ' +
          '--add Microsoft.VisualStudio.Workload.VCTools ' +
          '--add Microsoft.VisualStudio.Component.VC.ASAN --includeRecommended'
Install-Package -Id 'Microsoft.VisualStudio.2022.BuildTools' -Override $vcArgs
Install-Package -Id 'LLVM.LLVM'
Install-Package -Id 'Kitware.CMake'
Install-Package -Id 'Ninja-build.Ninja'

Write-Output 'Toolchain install finished. Open a new terminal so PATH updates apply.'
