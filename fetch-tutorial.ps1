Add-Type -AssemblyName System.Web

$outDir = 'C:\Users\lenovo\Doubao\chats\2026-12-12\new-chat-6\cpp-practice\学习'
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

$pages = @(
  @{ n = '01'; title = '基础语法';   slug = 'cpp-basic-syntax' },
  @{ n = '02'; title = '注释';       slug = 'cpp-comments' },
  @{ n = '03'; title = '变量';       slug = 'cpp-variable-types' },
  @{ n = '04'; title = '数据类型';   slug = 'cpp-data-types' },
  @{ n = '05'; title = '常量';       slug = 'cpp-constants-literals' },
  @{ n = '06'; title = '运算符';     slug = 'cpp-operators' },
  @{ n = '07'; title = '判断';       slug = 'cpp-decision' },
  @{ n = '08'; title = '循环';       slug = 'cpp-loops' },
  @{ n = '09'; title = '函数';       slug = 'cpp-functions' },
  @{ n = '10'; title = '数组';       slug = 'cpp-arrays' },
  @{ n = '11'; title = '字符串';     slug = 'cpp-strings' },
  @{ n = '12'; title = '指针';       slug = 'cpp-pointers' },
  @{ n = '13'; title = '引用';       slug = 'cpp-references' },
  @{ n = '14'; title = '类与对象';   slug = 'cpp-classes-objects' },
  @{ n = '15'; title = '继承';       slug = 'cpp-inheritance' },
  @{ n = '16'; title = '命名空间';   slug = 'cpp-namespaces' },
  @{ n = '17'; title = '输入输出';   slug = 'cpp-basic-input-output' },
  @{ n = '18'; title = '结构体';     slug = 'cpp-struct' },
  @{ n = '19'; title = '变量作用域'; slug = 'cpp-variable-scope' }
)

function Convert-Article([string]$html) {
    $script:codes = New-Object System.Collections.ArrayList

    # 代码块先抽出来单独处理，避免其他规则吃掉缩进
    $s = [regex]::Replace($html, '(?is)<pre[^>]*>(.*?)</pre>', {
        param($m)
        $t = $m.Groups[1].Value
        $t = [regex]::Replace($t, '(?is)<br\s*/?>', "`n")
        $t = [regex]::Replace($t, '(?is)<[^>]+>', '')
        $t = [System.Web.HttpUtility]::HtmlDecode($t)
        $t = $t -replace "`r`n", "`n"
        $t = $t.Trim("`n")
        $i = $script:codes.Count
        $script:codes.Add($t) | Out-Null
        "`n@@CODE$i@@`n"
    })

    $s = [regex]::Replace($s, '(?is)<script.*?</script>', '')
    $s = [regex]::Replace($s, '(?is)<style.*?</style>', '')
    $s = [regex]::Replace($s, '(?s)<!--.*?-->', '')
    # 「实例」这种小标题直接去掉，免得干扰阅读
    $s = [regex]::Replace($s, '(?is)<h2[^>]*class="example"[^>]*>.*?</h2>', '')
    $s = [regex]::Replace($s, '(?is)<br\s*/?>', "`n")
    $s = [regex]::Replace($s, '(?is)</(p|div|li|ul|ol|h1|h2|h3|h4|h5|h6|tr|table|blockquote)>', "`n")
    $s = [regex]::Replace($s, '(?is)<(td|th)[^>]*>', ' | ')
    $s = [regex]::Replace($s, '(?is)<[^>]+>', '')
    $s = [System.Web.HttpUtility]::HtmlDecode($s)
    $s = $s -replace "`r`n", "`n"
    $s = $s -replace "`t", '    '
    $s = [regex]::Replace($s, '[ ]{3,}', ' ')
    $s = [regex]::Replace($s, "(?m)^[ ]+", '')
    $s = [regex]::Replace($s, "`n{3,}", "`n`n")

    for ($i = 0; $i -lt $script:codes.Count; $i++) {
        $body = $script:codes[$i]
        $s = $s.Replace("@@CODE$i@@", ('```cpp' + "`n" + $body + "`n" + '```'))
    }
    return $s.Trim()
}

$ok = 0
foreach ($p in $pages) {
    $url = "https://www.runoob.com/cplusplus/$($p.slug).html"
    try {
        $r = Invoke-WebRequest -Uri $url -UseBasicParsing -TimeoutSec 25
    } catch {
        Write-Output "FAIL $($p.n) $url : $($_.Exception.Message)"
        continue
    }
    $h = $r.Content

    $key = 'class="article-intro"'
    $k = $h.IndexOf($key)
    if ($k -lt 0) { Write-Output "FAIL $($p.n) 找不到正文容器"; continue }
    $start = $h.IndexOf('>', $k) + 1

    $end = $h.Length
    foreach ($m in @('AI 思考中', 'id="comments"', 'class="title"', 'article-footer')) {
        $j = $h.IndexOf($m, $start)
        if ($j -gt $start -and $j -lt $end) { $end = $j }
    }
    $body = $h.Substring($start, $end - $start)
    $text = Convert-Article $body

    # 第一行是页面大标题，换成统一格式
    $lines = $text -split "`n"
    if ($lines.Count -gt 0 -and $lines[0] -match '^C\+\+') { $lines = $lines[1..($lines.Count - 1)] }
    $text = ($lines -join "`n").Trim()

    $header = "# $($p.n) $($p.title)`n来源：$url（菜鸟教程，个人学习用，勿再分发）`n" + ('-' * 30) + "`n`n"
    $file = Join-Path $outDir "$($p.n)-$($p.title).txt"
    [System.IO.File]::WriteAllText($file, $header + $text + "`n", (New-Object System.Text.UTF8Encoding($false)))
    Write-Output "OK $($p.n) $($p.title)  $([Math]::Round(($header.Length + $text.Length)/1024,1)) KB"
    $ok++
}
Write-Output "DONE ok=$ok"