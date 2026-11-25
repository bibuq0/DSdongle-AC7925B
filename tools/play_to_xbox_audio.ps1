# 把默认播放设备临时切到 "耳机 (Xbox Controller)"，播一段测试音，再切回原设备。
# 目的：强制 Windows 打开 GIP 的 ISO 音频流（SET_INTERFACE alt 1）。
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class AudioSwitch
{
    [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")]
    private class MMDeviceEnumerator { }

    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IMMDeviceEnumerator
    {
        int EnumAudioEndpoints(int dataFlow, int stateMask, out IMMDeviceCollection devices);
        int GetDefaultAudioEndpoint(int dataFlow, int role, out IMMDevice device);
        int GetDevice([MarshalAs(UnmanagedType.LPWStr)] string id, out IMMDevice device);
        int RegisterEndpointNotificationCallback(IntPtr client);
        int UnregisterEndpointNotificationCallback(IntPtr client);
    }

    [ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IMMDeviceCollection
    {
        int GetCount(out int count);
        int Item(int index, out IMMDevice device);
    }

    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IMMDevice
    {
        int Activate(ref Guid iid, int clsCtx, IntPtr activationParams,
                     [MarshalAs(UnmanagedType.IUnknown)] out object iface);
        int OpenPropertyStore(int access, out IPropertyStore props);
        int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id);
        int GetState(out int state);
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PROPERTYKEY { public Guid fmtid; public int pid; }

    [StructLayout(LayoutKind.Explicit)]
    public struct PROPVARIANT
    {
        [FieldOffset(0)] public short vt;
        [FieldOffset(8)] public IntPtr pointerValue;
    }

    [ComImport, Guid("886d8eeb-8cf2-4446-8d02-cdba1dbdcf99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IPropertyStore
    {
        int GetCount(out int count);
        int GetAt(int index, out PROPERTYKEY key);
        int GetValue(ref PROPERTYKEY key, out PROPVARIANT value);
        int SetValue(ref PROPERTYKEY key, ref PROPVARIANT value);
        int Commit();
    }

    [ComImport, Guid("f8679f50-850a-41cf-9c72-430f290290c8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IPolicyConfig
    {
        int GetMixFormat([MarshalAs(UnmanagedType.LPWStr)] string id, out IntPtr format);
        int GetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id, bool bDefault, out IntPtr format);
        int ResetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id);
        int SetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr endpoint, IntPtr mix);
        int GetProcessingPeriod([MarshalAs(UnmanagedType.LPWStr)] string id, bool bDefault, out long a, out long b);
        int SetProcessingPeriod([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr period);
        int GetShareMode([MarshalAs(UnmanagedType.LPWStr)] string id, out IntPtr mode);
        int SetShareMode([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr mode);
        int GetPropertyValue([MarshalAs(UnmanagedType.LPWStr)] string id, ref PROPERTYKEY key, out PROPVARIANT value);
        int SetPropertyValue([MarshalAs(UnmanagedType.LPWStr)] string id, ref PROPERTYKEY key, ref PROPVARIANT value);
        int SetDefaultEndpoint([MarshalAs(UnmanagedType.LPWStr)] string id, int role);
        int SetEndpointVisibility([MarshalAs(UnmanagedType.LPWStr)] string id, bool visible);
    }

    [ComImport, Guid("870af99c-171d-4f9e-af0d-e63df40c2bc9")]
    private class PolicyConfigClient { }

    private static readonly PROPERTYKEY PKEY_FriendlyName =
        new PROPERTYKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 14 };

    private static string GetName(IMMDevice dev)
    {
        IPropertyStore store;
        if (dev.OpenPropertyStore(0, out store) != 0) return null;
        PROPERTYKEY key = PKEY_FriendlyName;
        PROPVARIANT v;
        if (store.GetValue(ref key, out v) != 0) return null;
        return Marshal.PtrToStringUni(v.pointerValue);
    }

    public static string FindRender(string keyword)
    {
        var en = (IMMDeviceEnumerator)new MMDeviceEnumerator();
        IMMDeviceCollection col;
        en.EnumAudioEndpoints(0 /*eRender*/, 1 /*ACTIVE*/, out col);
        int n; col.GetCount(out n);
        for (int i = 0; i < n; i++)
        {
            IMMDevice d; col.Item(i, out d);
            string name = GetName(d);
            if (name != null && name.Contains(keyword))
            {
                string id; d.GetId(out id);
                Console.WriteLine("found render: " + name);
                return id;
            }
        }
        return null;
    }

    public static string GetDefaultRenderId(int role)
    {
        var en = (IMMDeviceEnumerator)new MMDeviceEnumerator();
        IMMDevice d;
        if (en.GetDefaultAudioEndpoint(0, role, out d) != 0) return null;
        string id; d.GetId(out id);
        return id;
    }

    public static void SetDefault(string id)
    {
        var pc = (IPolicyConfig)new PolicyConfigClient();
        // 0=eConsole 1=eMultimedia 2=eCommunications，SoundPlayer/winmm 走 multimedia
        for (int role = 0; role <= 2; role++)
        {
            int hr = pc.SetDefaultEndpoint(id, role);
            if (hr != 0) throw new Exception("SetDefaultEndpoint role " + role + " failed hr=0x" + hr.ToString("X8"));
        }
    }
}
'@

$keyword = 'Xbox Controller'
$target = [AudioSwitch]::FindRender($keyword)
if (-not $target) { Write-Output 'TARGET_NOT_FOUND'; exit 2 }

$old = [AudioSwitch]::GetDefaultRenderId(1)
Write-Output ("old multimedia default: " + $old)
Write-Output ("switch to:  " + $target)
[AudioSwitch]::SetDefault($target)
Start-Sleep -Milliseconds 800
foreach ($r in 0,1,2) { Write-Output ("default role " + $r + " = " + [AudioSwitch]::GetDefaultRenderId($r)) }

# 生成 2 秒 440Hz 正弦 WAV 并播放
$wav = Join-Path $env:TEMP 'gip_tone.wav'
$rate = 48000
$secs = 2
$samples = $rate * $secs
$ms = New-Object System.IO.MemoryStream
$bw = New-Object System.IO.BinaryWriter($ms)
$bw.Write([Text.Encoding]::ASCII.GetBytes('RIFF'))
$bw.Write([int](36 + $samples * 4))
$bw.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt '))
$bw.Write([int]16); $bw.Write([int16]1); $bw.Write([int16]2)
$bw.Write([int]$rate); $bw.Write([int]($rate * 4))
$bw.Write([int16]4); $bw.Write([int16]16)
$bw.Write([Text.Encoding]::ASCII.GetBytes('data'))
$bw.Write([int]($samples * 4))
for ($i = 0; $i -lt $samples; $i++) {
    $v = [int16](12000 * [math]::Sin(2 * [math]::PI * 440 * $i / $rate))
    $bw.Write($v); $bw.Write($v)
}
$bw.Flush()
[IO.File]::WriteAllBytes($wav, $ms.ToArray())
$bw.Close()

Write-Output 'playing 2s 440Hz tone...'
$player = New-Object System.Media.SoundPlayer($wav)
$player.PlaySync()
Write-Output 'tone done'

Start-Sleep -Milliseconds 500
if ($old) { [AudioSwitch]::SetDefault($old); Write-Output 'restored default' }
