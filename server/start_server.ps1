$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot
$env:PYTHONIOENCODING = 'utf-8'

$serverPython = $null
foreach ($candidate in Get-Command py.exe, python.exe -CommandType Application -All -ErrorAction SilentlyContinue) {
    try {
        & $candidate.Source -c 'import uvicorn' 2>$null
        if ($LASTEXITCODE -eq 0) {
            $serverPython = $candidate.Source
            break
        }
    } catch {
        continue
    }
}
if (-not $serverPython) {
    throw 'Python с установленным uvicorn не найден. Установите зависимости из server/requirements.txt.'
}

& $serverPython -m uvicorn main:app --host 0.0.0.0 --port 8000 --no-access-log
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
