# ================= ГАРАНТИЯ ПРАВИЛЬНОЙ КОДИРОВКИ =================
$OutputEncoding = [System.Text.Encoding]::UTF8
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
[Console]::InputEncoding = [System.Text.Encoding]::UTF8
# =================================================================

# ================= НАСТРОЙКИ СКРИПТА =================
$URL = "http://nl-sp-p3pg-ad1.ao.nlmk:28443/GantPool/GetGantDescr"
$TotalRequests = 10000
$MaxConcurrency = 100
$TimeoutSeconds = 10

# Настройки Basic Auth
$Username = "login1"
$Password = "pass1"

# Диапазон для случайных ID (от 1 до указанного числа)
$MaxHeatNo = 1000
# ======================================================

Clear-Host
Write-Host "Запуск бенчмарка с динамическими ID (1-$MaxHeatNo) для $URL..." -ForegroundColor Cyan
Write-Host "Всего запросов: $TotalRequests (Параллельность: $MaxConcurrency)`n"

# Генерируем уникальный суффикс для избежания конфликтов в памяти сессии
$Guid = [Guid]::NewGuid().ToString("N")
$ClassName = "WebBenchmark_$Guid"
$ClientName = "TimeoutWebClient_$Guid"

# Динамически компилируем чистый C# код на базе классического WebClient
$CSharpCode = @"
using System;
using System.Net;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Collections.Concurrent;

public class $ClientName : WebClient 
{
    private int _timeoutMs;
    public $ClientName(int timeoutSec) { _timeoutMs = timeoutSec * 1000; }
    protected override WebRequest GetWebRequest(Uri address) {
        WebRequest request = base.GetWebRequest(address);
        if (request != null) { request.Timeout = _timeoutMs; }
        return request;
    }
}

public class $ClassName 
{
    // Прогресс-данные: сколько запросов завершилось (для вывода прогресса).
    private static long _completed;
    private static long _cacheHits;
    private static long _cacheMisses;
    private static long _cacheExpired;

    public static string[] Run(string url, string username, string password, int totalRequests, int maxConcurrency, int timeoutSec, int maxHeatNo) 
    {
        ServicePointManager.ServerCertificateValidationCallback = (sender, cert, chain, sslPolicyErrors) => true;
        ServicePointManager.DefaultConnectionLimit = maxConcurrency;

        // Предварительно генерируем строку Basic-авторизации
        string authInfo = username + ":" + password;
        string authHeaderValue = "Basic " + Convert.ToBase64String(Encoding.UTF8.GetBytes(authInfo));

        _completed = 0;
        _cacheHits = 0;
        _cacheMisses = 0;
        _cacheExpired = 0;

        var results = new ConcurrentBag<string>();
        var semaphore = new SemaphoreSlim(maxConcurrency, maxConcurrency);
        var tasks = new Task[totalRequests];
        
        // Используем ThreadLocal для безопасной генерации случайных чисел в многопоточном режиме
        var random = new ThreadLocal<Random>(() => new Random(Guid.NewGuid().GetHashCode()));

        for (int i = 0; i < totalRequests; i++) 
        {
            semaphore.Wait();
            tasks[i] = Task.Run(() => {
                using (var client = new $ClientName(timeoutSec)) 
                {
                    client.Headers[HttpRequestHeader.ContentType] = "application/json";
                    // Добавляем заголовок Basic Auth
                    client.Headers[HttpRequestHeader.Authorization] = authHeaderValue;
                    client.Encoding = Encoding.UTF8;

                    // Генерируем случайный ID для текущего запроса
                    int currentId = random.Value.Next(1, maxHeatNo + 1);
                    string dynamicBody = "{\"jsonrpc\": \"2.0\", \"method\": \"GetHeatData\", \"id\": 1, \"params\": {\"timestamp\": 0, \"p_heat_no\": " + currentId + "}}";

                    try {
                        string response = client.UploadString(url, "POST", dynamicBody);
                        results.Add("200 OK");
                        TrackCacheStatus(client.ResponseHeaders["X-Cache-Status"]);
                    }
                    catch (WebException ex) {
                        HttpWebResponse response = ex.Response as HttpWebResponse;
                        if (response != null) {
                            results.Add("HTTP " + (int)response.StatusCode + " (" + response.StatusDescription + ")");
                            TrackCacheStatus(response.Headers["X-Cache-Status"]);
                        } else {
                            results.Add("Ошибка сети: " + ex.Message);
                        }
                    }
                    catch (Exception ex) {
                        results.Add("Критическая ошибка: " + ex.Message);
                    }
                    finally {
                        Interlocked.Increment(ref _completed);
                        semaphore.Release();
                    }
                }
            });
        }

        Task.WaitAll(tasks);
        return results.ToArray();
    }

    private static void TrackCacheStatus(string status)
    {
        if (string.IsNullOrEmpty(status)) { return; }
        if (status.StartsWith("HIT", StringComparison.OrdinalIgnoreCase)) { Interlocked.Increment(ref _cacheHits); }
        else if (status.StartsWith("EXPIRED", StringComparison.OrdinalIgnoreCase)) { Interlocked.Increment(ref _cacheExpired); }
        else { Interlocked.Increment(ref _cacheMisses); }
    }

    public static long[] GetCacheStats()
    {
        return new long[] { _cacheHits, _cacheMisses, _cacheExpired, _completed };
    }

    public static long GetCompleted() { return _completed; }
}
"@

# Компилируем C# класс прямо в памяти
Add-Type -TypeDefinition $CSharpCode -ErrorAction Stop

# Запуск таймера
$Stopwatch = [System.Diagnostics.Stopwatch]::StartNew()

# Запускаем бенчмарк в фоновом runspace, чтобы в основном потоке показывать прогресс.
$Runspace = [System.Management.Automation.Runspaces.RunspaceFactory]::CreateRunspace()
$Runspace.Open()
$Runspace.SessionStateProxy.SetVariable("ClassName", $ClassName)
$Runspace.SessionStateProxy.SetVariable("URL", $URL)
$Runspace.SessionStateProxy.SetVariable("Username", $Username)
$Runspace.SessionStateProxy.SetVariable("Password", $Password)
$Runspace.SessionStateProxy.SetVariable("TotalRequests", $TotalRequests)
$Runspace.SessionStateProxy.SetVariable("MaxConcurrency", $MaxConcurrency)
$Runspace.SessionStateProxy.SetVariable("TimeoutSeconds", $TimeoutSeconds)
$Runspace.SessionStateProxy.SetVariable("MaxHeatNo", $MaxHeatNo)
$Runspace.SessionStateProxy.SetVariable("Expression", "[$ClassName]::Run(`$URL, `$Username, `$Password, `$TotalRequests, `$MaxConcurrency, `$TimeoutSeconds, `$MaxHeatNo)")

$PowerShell = [System.Management.Automation.PowerShell]::Create()
$PowerShell.Runspace = $Runspace
$PowerShell.AddScript('$Results = Invoke-Expression $Expression; $Results') | Out-Null
$AsyncResult = $PowerShell.BeginInvoke()

# Прогресс: опрашиваем счётчик завершённых запросов каждые 200 мс.
# Получаем объект типа скомпилированного класса для вызова статических методов.
$BenchType = [System.AppDomain]::CurrentDomain.GetAssemblies() |
    ForEach-Object { $_.GetType($ClassName) } |
    Where-Object { $_ -ne $null } |
    Select-Object -First 1

$LastPercent = -1
while (-not $AsyncResult.IsCompleted) {
    $Done = [long]$BenchType.GetMethod("GetCompleted").Invoke($null, $null)
    $Percent = [int](($Done / $TotalRequests) * 100)
    if ($Percent -ne $LastPercent) {
        $LastPercent = $Percent
        $DoneDisplay = [math]::Min($Done, $TotalRequests)
        Write-Host ("Прогресс: {0}/{1} ({2}%)" -f $DoneDisplay, $TotalRequests, $Percent) -ForegroundColor DarkGray -NoNewline
        Write-Host "  " -NoNewline
        Write-Host (("=" * [int]($Percent / 2)) + ">") -ForegroundColor Cyan -NoNewline
        Write-Host ""
    }
    Start-Sleep -Milliseconds 200
}

# Забираем результат и завершаем runspace
$Results = $PowerShell.EndInvoke($AsyncResult)
$PowerShell.Dispose()
$Runspace.Close()

# Остановка таймера
$Stopwatch.Stop()
$TotalTimeSec = $Stopwatch.Elapsed.TotalSeconds

# Статистика кеша (HIT/MISS/EXPIRED) из статических счётчиков C#-класса
$CacheStats = $BenchType.GetMethod("GetCacheStats").Invoke($null, $null)
$CacheHits = [long]$CacheStats[0]
$CacheMisses = [long]$CacheStats[1]
$CacheExpired = [long]$CacheStats[2]

# Группируем текстовые результаты
$GroupedResults = $Results | Group-Object | ForEach-Object { [PSCustomObject]@{ Status = $_.Name; Count = $_.Count } }

# Безопасный подсчет успешных запросов
$SuccessGroup = $GroupedResults | Where-Object { $_.Status -eq "200 OK" }
$SuccessCount = if ($SuccessGroup) { $SuccessGroup.Count } else { 0 }

$SuccessRate = if ($TotalRequests -gt 0) { ($SuccessCount / $TotalRequests) * 100 } else { 0 }
$RPS = if ($TotalTimeSec -gt 0) { $TotalRequests / $TotalTimeSec } else { 0 }

# Вывод результатов
Write-Host "========== РЕЗУЛЬТАТЫ ==========" -ForegroundColor Green
Write-Host "Затрачено времени : " -NoNewline; Write-Host ([string]::Format("{0:N2} сек", $TotalTimeSec)) -ForegroundColor Yellow
Write-Host "Успешных (200 OK) : " -NoNewline; Write-Host "$SuccessCount из $TotalRequests" -ForegroundColor Green

# Выводим детализацию по всем ошибкам
$HasErrors = $false
foreach ($group in ($GroupedResults | Sort-Object Count -Descending)) {
    if ($group.Status -ne "200 OK") {
        $HasErrors = $true
        Write-Host "Неуспешный запрос : " -NoNewline
        Write-Host "$($group.Status)" -ForegroundColor Red -NoNewline
        Write-Host " ($($group.Count) шт.)" -ForegroundColor Gray
    }
}

if (-not $HasErrors) {
    Write-Host "Ошибки            : " -NoNewline; Write-Host "0 из $TotalRequests" -ForegroundColor Green
}

# Статистика кеша POST-запросов (на основе заголовка X-Cache-Status)
$CacheTotal = $CacheHits + $CacheMisses + $CacheExpired
Write-Host "---------- КЕШ POST-ЗАПРОСОВ (X-Cache-Status) ----------" -ForegroundColor Cyan
Write-Host "Попаданий (HIT)  : " -NoNewline; Write-Host "$CacheHits" -ForegroundColor Green
Write-Host "Промахов (MISS)  : " -NoNewline; Write-Host "$CacheMisses" -ForegroundColor Yellow
Write-Host "Истёкших (EXPIRED): " -NoNewline; Write-Host "$CacheExpired" -ForegroundColor Gray
if ($CacheTotal -gt 0) {
    $CacheHitRate = ($CacheHits / $CacheTotal) * 100
    Write-Host "Процент попаданий: " -NoNewline; Write-Host ([string]::Format("{0:N2}%", $CacheHitRate)) -ForegroundColor Green
} else {
    Write-Host "Процент попаданий: " -NoNewline; Write-Host "нет данных (заголовок X-Cache-Status не получен)" -ForegroundColor Red
}
Write-Host "-------------------------------------------------------" -ForegroundColor Cyan

Write-Host "Процент успеха    : " -NoNewline; Write-Host ([string]::Format("{0:N2}%", $SuccessRate)) -ForegroundColor Yellow
Write-Host "Запросов в секунду: " -NoNewline; Write-Host ([string]::Format("{0:N2} RPS", $RPS)) -ForegroundColor Cyan
Write-Host "================================" -ForegroundColor Green

