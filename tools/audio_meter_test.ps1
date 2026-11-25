# 播放测试音的同时读取目标端点的峰值电平，判断 Windows 到底有没有往它渲染。
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class AudioMeter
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

    [ComImport, Guid("C02216F6-8C67-4B5B-9D00-D008E73E0064"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IAudioMeterInformation
    {
        int GetPeakValue(out float peak);
        int GetMeteringChannelCount(out int count);
        int GetChannelsPeakValues(int count, [Out] float[] peaks);
        int QueryHardwareSupport(out int mask);
    }

    private static readonly PROPERTYKEY PKEY_FriendlyName =
        new PROPERTYKEY { fmtid = new Guid("a45c254e-df1c-4efd-8020-67d146a850e0"), pid = 14 };

    public static string FindRender(string keyword)
    {
        var en = (IMMDeviceEnumerator)new MMDeviceEnumerator();
        IMMDeviceCollection col;
        en.EnumAudioEndpoints(0, 1, out col);
        int n; col.GetCount(out n);
        for (int i = 0; i < n; i++)
        {
            IMMDevice d; col.Item(i, out d);
            IPropertyStore st;
            if (d.OpenPropertyStore(0, out st) != 0) continue;
            PROPERTYKEY key = PKEY_FriendlyName;
            PROPVARIANT v;
            if (st.GetValue(ref key, out v) != 0) continue;
            string name = Marshal.PtrToStringUni(v.pointerValue);
            if (name != null && name.Contains(keyword))
            {
                string id; d.GetId(out id);
                Console.WriteLine("meter target: " + name);
                return id;
            }
        }
        return null;
    }

    public static IAudioMeterInformation OpenMeter(string id)
    {
        var en = (IMMDeviceEnumerator)new MMDeviceEnumerator();
        IMMDevice d;
        if (en.GetDevice(id, out d) != 0) return null;
        Guid iid = new Guid("C02216F6-8C67-4B5B-9D00-D008E73E0064");
        object o;
        if (d.Activate(ref iid, 0, IntPtr.Zero, out o) != 0) return null;
        return (IAudioMeterInformation)o;
    }

    public static float MeasureMax(string id, int samples, int intervalMs)
    {
        var meter = OpenMeter(id);
        if (meter == null) return -1f;
        float max = 0;
        for (int i = 0; i < samples; i++)
        {
            System.Threading.Thread.Sleep(intervalMs);
            float p; meter.GetPeakValue(out p);
            if (p > max) max = p;
        }
        return max;
    }

    public static float Peak(IAudioMeterInformation meter)
    {
        float p; meter.GetPeakValue(out p); return p;
    }
}
'@

$id = [AudioMeter]::FindRender('Xbox Controller')
if (-not $id) { Write-Output 'TARGET_NOT_FOUND'; exit 2 }
$meter = [AudioMeter]::OpenMeter($id)
if (-not $meter) { Write-Output 'METER_FAILED'; exit 2 }

# 生成 4 秒音并异步播放
$rate = 48000; $secs = 4; $samples = $rate * $secs
$ms = New-Object System.IO.MemoryStream
$bw = New-Object System.IO.BinaryWriter($ms)
$bw.Write([Text.Encoding]::ASCII.GetBytes('RIFF')); $bw.Write([int](36 + $samples * 4))
$bw.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt ')); $bw.Write([int]16); $bw.Write([int16]1)
$bw.Write([int16]2); $bw.Write([int]$rate); $bw.Write([int]($rate * 4))
$bw.Write([int16]4); $bw.Write([int16]16)
$bw.Write([Text.Encoding]::ASCII.GetBytes('data')); $bw.Write([int]($samples * 4))
for ($i = 0; $i -lt $samples; $i++) { $v = [int16](12000 * [math]::Sin(2 * [math]::PI * 440 * $i / $rate)); $bw.Write($v); $bw.Write($v) }
$bw.Flush(); $wav = Join-Path $env:TEMP 'gip_meter.wav'; [IO.File]::WriteAllBytes($wav, $ms.ToArray()); $bw.Close()

$player = New-Object System.Media.SoundPlayer($wav)
$player.Play()
$max = [AudioMeter]::MeasureMax($id, 20, 150)
$player.Stop()
Write-Output ("MAX PEAK = " + [math]::Round($max, 4))
