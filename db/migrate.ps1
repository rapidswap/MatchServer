# 아직 적용 안 된 db/migrations/V*.sql을 번호 순서대로 적용하고 schema_migrations에 기록한다.
# 사용 (MatchServer 루트): powershell -ExecutionPolicy Bypass -File .\db\migrate.ps1
# DDL 권한이 필요해서 root로 접속한다. 서버 계정(matchserver)에는 DDL 권한이 없다.
# - 개발 PC: root 로그인 경로(msroot)를 쓴다 (기본값).
# - Jenkins(SYSTEM 계정에는 로그인 경로가 없다): run-migrate.ps1이 -DefaultsFile(root 접속 정보가 든 임시 옵션 파일)과
#   -MysqlExe를 넘겨준다. DefaultsFile이 있으면 LoginPath보다 우선한다.
param(
    [string]$LoginPath = "msroot",
    [string]$Database = "matchserver",
    [string]$DefaultsFile = "",
    [string]$MysqlExe = "C:\Program Files\MySQL\MySQL Server 8.4\bin\mysql.exe"
)
$ErrorActionPreference = "Stop"
$mysql = $MysqlExe
$migrationsDir = Join-Path $PSScriptRoot "migrations"

function Invoke-Sql([string]$Sql, [string]$Db = "")
{
    # --defaults-extra-file / --login-path는 다른 옵션보다 반드시 앞에 와야 한다
    $auth = if ($DefaultsFile) { "--defaults-extra-file=$DefaultsFile" } else { "--login-path=$LoginPath" }
    $mysqlArgs = @($auth, "--default-character-set=utf8mb4", "-N", "-B")
    if ($Db) { $mysqlArgs += $Db }
    $mysqlArgs += @("-e", $Sql)
    $out = & $mysql @mysqlArgs
    if ($LASTEXITCODE -ne 0) { throw "mysql failed: $Sql" }
    return $out
}

# 1) DB와 기록 테이블 (없으면 만든다)
Invoke-Sql "CREATE DATABASE IF NOT EXISTS $Database CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci;"
Invoke-Sql "CREATE TABLE IF NOT EXISTS schema_migrations (version INT UNSIGNED PRIMARY KEY, name VARCHAR(128) NOT NULL, applied_at DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP) ENGINE = InnoDB;" $Database

# 2) 이미 적용된 번호
$applied = @(Invoke-Sql "SELECT version FROM schema_migrations;" $Database) | ForEach-Object { [int]$_ }

# 3) 파일 이름 순서대로 (V001, V002 ... 0을 채워야 순서가 맞다)
$files = Get-ChildItem $migrationsDir -Filter "V*__*.sql" | Sort-Object Name
foreach ($file in $files)
{
    if ($file.Name -notmatch '^V(\d+)__(\w+)\.sql$') { throw "bad migration file name: $($file.Name)" }
    $version = [int]$Matches[1]
    $name = $Matches[2]
    if ($applied -contains $version) { continue }

    Write-Host "apply V$version $name"
    $path = $file.FullName -replace '\\', '/'
    Invoke-Sql "source $path" $Database   # 실패하면 throw → 기록하지 않고 멈춘다
    Invoke-Sql "INSERT INTO schema_migrations (version, name) VALUES ($version, '$name');" $Database
}

$current = Invoke-Sql "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;" $Database
Write-Host "schema version: $current"