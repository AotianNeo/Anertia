// Pure-Go Windows PE resource (.syso) generator for Anertia Setup GUI.
// Embeds multi-resolution PNG-backed RT_ICON + RT_GROUP_ICON, RT_VERSION, and
// RT_MANIFEST (Common-Controls v6 + PerMonitorV2 DPI + asInvoker) for both
// windows/amd64 and windows/arm64 with zero external tools or CGO.
package main

import (
	"bytes"
	"encoding/binary"
	"flag"
	"fmt"
	"image"
	"image/color"
	"image/png"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"unicode/utf16"
)

const (
	rtIcon      uint32 = 3
	rtGroupIcon uint32 = 14
	rtVersion   uint32 = 16
	rtManifest  uint32 = 24

	langEnUS uint32 = 0x0409

	machineAMD64 uint16 = 0x8664
	machineARM64 uint16 = 0xAA64

	relAMD64Addr32NB uint16 = 0x0003
	relARM64Addr32NB uint16 = 0x0002
)

type resItem struct {
	typeID uint32
	nameID uint32
	langID uint32
	data   []byte
}

func main() {
	verFlag := flag.String("version", "1.2.2", "Semantic version (e.g. 1.2.2)")
	outDir := flag.String("out", ".", "Output directory for rsrc_windows_*.syso")
	previewPNG := flag.String("preview-png", "", "Optional path to dump 256x256 icon PNG preview")
	flag.Parse()

	v1, v2, v3, v4, verStr := parseVersion(*verFlag)

	items, icon256, err := buildResources(v1, v2, v3, v4, verStr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "buildResources error: %v\n", err)
		os.Exit(1)
	}
	if *previewPNG != "" {
		if err := os.WriteFile(*previewPNG, icon256, 0o644); err != nil {
			fmt.Fprintf(os.Stderr, "write preview png error: %v\n", err)
			os.Exit(1)
		}
	}

	targets := []struct {
		arch    string
		machine uint16
		relType uint16
	}{
		{"amd64", machineAMD64, relAMD64Addr32NB},
		{"arm64", machineARM64, relARM64Addr32NB},
	}

	for _, t := range targets {
		coff := buildCOFF(t.machine, t.relType, items)
		outPath := filepath.Join(*outDir, fmt.Sprintf("rsrc_windows_%s.syso", t.arch))
		if err := os.WriteFile(outPath, coff, 0o644); err != nil {
			fmt.Fprintf(os.Stderr, "write %s error: %v\n", outPath, err)
			os.Exit(1)
		}
		fmt.Printf("[+] Generated %s (%d bytes, version %s)\n", outPath, len(coff), verStr)
	}
}

func parseVersion(raw string) (uint16, uint16, uint16, uint16, string) {
	s := strings.TrimSpace(strings.TrimPrefix(raw, "v"))
	if idx := strings.IndexAny(s, "-+"); idx != -1 {
		s = s[:idx]
	}
	parts := strings.Split(s, ".")
	nums := [4]uint16{1, 1, 0, 0}
	for i := 0; i < len(parts) && i < 4; i++ {
		if n, err := strconv.Atoi(parts[i]); err == nil && n >= 0 && n <= 65535 {
			nums[i] = uint16(n)
		}
	}
	return nums[0], nums[1], nums[2], nums[3], fmt.Sprintf("%d.%d.%d.%d", nums[0], nums[1], nums[2], nums[3])
}

func buildResources(v1, v2, v3, v4 uint16, verStr string) ([]resItem, []byte, error) {
	var items []resItem
	var icon256 []byte

	sizes := []int{16, 32, 48, 256}
	var grpBuf bytes.Buffer
	binary.Write(&grpBuf, binary.LittleEndian, uint16(0))
	binary.Write(&grpBuf, binary.LittleEndian, uint16(1))
	binary.Write(&grpBuf, binary.LittleEndian, uint16(len(sizes)))

	for idx, sz := range sizes {
		pngBytes, err := renderAnertiaIconPNG(sz)
		if err != nil {
			return nil, nil, err
		}
		if sz == 256 {
			icon256 = pngBytes
		}
		iconID := uint16(idx + 1)
		items = append(items, resItem{
			typeID: rtIcon,
			nameID: uint32(iconID),
			langID: langEnUS,
			data:   pngBytes,
		})
		dim := byte(sz)
		if sz >= 256 {
			dim = 0
		}
		grpBuf.WriteByte(dim)
		grpBuf.WriteByte(dim)
		grpBuf.WriteByte(0)
		grpBuf.WriteByte(0)
		binary.Write(&grpBuf, binary.LittleEndian, uint16(1))
		binary.Write(&grpBuf, binary.LittleEndian, uint16(32))
		binary.Write(&grpBuf, binary.LittleEndian, uint32(len(pngBytes)))
		binary.Write(&grpBuf, binary.LittleEndian, iconID)
	}

	items = append(items, resItem{
		typeID: rtGroupIcon,
		nameID: 1,
		langID: langEnUS,
		data:   grpBuf.Bytes(),
	})

	items = append(items, resItem{
		typeID: rtVersion,
		nameID: 1,
		langID: langEnUS,
		data:   buildVersionInfo(v1, v2, v3, v4, verStr),
	})

	manifest := fmt.Sprintf(`<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0" xmlns:asmv3="urn:schemas-microsoft-com:asm.v3">
  <assemblyIdentity version="%s" processorArchitecture="*" name="AotianNeo.Anertia.Setup" type="win32"/>
  <description>Anertia - Zero-Inertia Kernel Storage Accelerator Setup</description>
  <dependency>
    <dependentAssembly>
      <assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" version="6.0.0.0" processorArchitecture="*" publicKeyToken="6595b64144ccf1df" language="*"/>
    </dependentAssembly>
  </dependency>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security>
      <requestedPrivileges>
        <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
      </requestedPrivileges>
    </security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
      <supportedOS Id="{1f676c76-80e1-4239-95bb-83d0f6d0da78}"/>
      <supportedOS Id="{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}"/>
      <supportedOS Id="{35138b9a-5d96-4fbd-8e2d-a2440225f93a}"/>
    </application>
  </compatibility>
  <asmv3:application>
    <asmv3:windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
      <longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware>
    </asmv3:windowsSettings>
  </asmv3:application>
</assembly>
`, verStr)

	items = append(items, resItem{
		typeID: rtManifest,
		nameID: 1,
		langID: langEnUS,
		data:   []byte(manifest),
	})

	return items, icon256, nil
}

// renderAnertiaIconPNG procedurally renders the Anertia emblem at 4x supersampling:
// Deep obsidian-cobalt squircle + concentric mechanical platter arcs on left
// collapsing across an International Orange (#FF4F00) vertical meridian into a
// crisp horizontal zero-inertia laminar beam on the right.
func renderAnertiaIconPNG(size int) ([]byte, error) {
	const ss = 4
	w := size * ss
	img := image.NewNRGBA(image.Rect(0, 0, size, size))
	fw := float64(w)

	for py := 0; py < size; py++ {
		for px := 0; px < size; px++ {
			var rSum, gSum, bSum, aSum float64
			for sy := 0; sy < ss; sy++ {
				for sx := 0; sx < ss; sx++ {
					nx := ((float64(px*ss+sx)+0.5)/fw)*2.0 - 1.0
					ny := ((float64(py*ss+sy)+0.5)/fw)*2.0 - 1.0
					c := sampleAnertiaPixel(nx, ny)
					a := float64(c.A) / 255.0
					rSum += float64(c.R) * a
					gSum += float64(c.G) * a
					bSum += float64(c.B) * a
					aSum += a
				}
			}
			avgA := aSum / float64(ss*ss)
			if avgA <= 0.001 {
				img.SetNRGBA(px, py, color.NRGBA{0, 0, 0, 0})
			} else {
				img.SetNRGBA(px, py, color.NRGBA{
					R: clampU8(rSum / aSum),
					G: clampU8(gSum / aSum),
					B: clampU8(bSum / aSum),
					A: clampU8(avgA * 255.0),
				})
			}
		}
	}

	var buf bytes.Buffer
	if err := png.Encode(&buf, img); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

func sampleAnertiaPixel(x, y float64) color.NRGBA {
	ax, ay := math.Abs(x)-0.66, math.Abs(y)-0.66
	dx, dy := math.Max(ax, 0), math.Max(ay, 0)
	sdBox := math.Hypot(dx, dy) + math.Min(math.Max(ax, ay), 0) - 0.24
	if sdBox > 0 {
		return color.NRGBA{0, 0, 0, 0}
	}

	// Obsidian-to-deep-cobalt diagonal gradient
	t := clamp01((x*0.5 + y*0.45 + 1.0) * 0.5)
	r := lerp(11, 18, t)
	g := lerp(16, 44, t)
	b := lerp(30, 86, t)

	// Subtle rim light
	if sdBox > -0.048 {
		rim := clamp01((sdBox + 0.048) / 0.048)
		r = lerp(r, 86, rim*0.35)
		g = lerp(g, 165, rim*0.35)
		b = lerp(b, 248, rim*0.35)
	}

	// Left side (x <= -0.04): concentric mechanical platter arcs centered at (-0.18, 0)
	if x <= -0.03 {
		rad := math.Hypot(x+0.12, y)
		for _, ringR := range []float64{0.26, 0.44, 0.62} {
			d := math.Abs(rad - ringR)
			if d < 0.055 {
				alpha := clamp01(1.0 - d/0.055)
				r = lerp(r, 175, alpha*0.85)
				g = lerp(g, 208, alpha*0.85)
				b = lerp(b, 245, alpha*0.85)
			}
		}
	}

	// Right side (x >= 0.05): clean laminar zero-inertia horizontal beams
	if x >= 0.04 && x <= 0.68 {
		for idx, by := range []float64{-0.30, 0.0, 0.30} {
			thick := 0.045
			if idx == 1 {
				thick = 0.068
			}
			d := math.Abs(y - by)
			if d < thick {
				alpha := clamp01(1.0 - d/thick)
				if idx == 1 {
					r = lerp(r, 255, alpha)
					g = lerp(g, 255, alpha)
					b = lerp(b, 255, alpha)
				} else {
					r = lerp(r, 96, alpha*0.85)
					g = lerp(g, 192, alpha*0.85)
					b = lerp(b, 255, alpha*0.85)
				}
			}
		}
	}

	// Center vertical International Orange (#FF4F00) Phase-Transition Meridian
	if math.Abs(x) <= 0.058 && math.Abs(y) <= 0.66 {
		r, g, b = 255, 79, 0
	}
	// Glowing core node at (0, 0)
	coreD := math.Hypot(x, y)
	if coreD < 0.14 {
		a := clamp01(1.0 - coreD/0.14)
		r = lerp(r, 255, a)
		g = lerp(g, 236, a)
		b = lerp(b, 224, a)
	}

	return color.NRGBA{clampU8(r), clampU8(g), clampU8(b), 255}
}

func lerp(a, b, t float64) float64 { return a + (b-a)*t }
func clamp01(v float64) float64 {
	if v < 0 {
		return 0
	}
	if v > 1 {
		return 1
	}
	return v
}
func clampU8(v float64) uint8 {
	if v < 0 {
		return 0
	}
	if v > 255 {
		return 255
	}
	return uint8(math.Round(v))
}

func buildVersionInfo(v1, v2, v3, v4 uint16, verStr string) []byte {
	var ffi bytes.Buffer
	binary.Write(&ffi, binary.LittleEndian, uint32(0xFEEF04BD))
	binary.Write(&ffi, binary.LittleEndian, uint32(0x00010000))
	binary.Write(&ffi, binary.LittleEndian, (uint32(v1)<<16)|uint32(v2))
	binary.Write(&ffi, binary.LittleEndian, (uint32(v3)<<16)|uint32(v4))
	binary.Write(&ffi, binary.LittleEndian, (uint32(v1)<<16)|uint32(v2))
	binary.Write(&ffi, binary.LittleEndian, (uint32(v3)<<16)|uint32(v4))
	binary.Write(&ffi, binary.LittleEndian, uint32(0x3F))
	binary.Write(&ffi, binary.LittleEndian, uint32(0))
	binary.Write(&ffi, binary.LittleEndian, uint32(0x00040004))
	binary.Write(&ffi, binary.LittleEndian, uint32(0x00000001))
	binary.Write(&ffi, binary.LittleEndian, uint32(0))
	binary.Write(&ffi, binary.LittleEndian, uint32(0))
	binary.Write(&ffi, binary.LittleEndian, uint32(0))

	kvPairs := [][2]string{
		{"CompanyName", "Anertia Project"},
		{"FileDescription", "Anertia - Zero-Inertia Kernel Storage Accelerator Setup"},
		{"FileVersion", verStr},
		{"InternalName", "anertia-setup"},
		{"LegalCopyright", "MIT License - Anertia Contributors"},
		{"OriginalFilename", "Anertia-Setup.exe"},
		{"ProductName", "Anertia"},
		{"ProductVersion", verStr},
	}

	var strChildren bytes.Buffer
	for _, kv := range kvPairs {
		pad4(&strChildren)
		strChildren.Write(verStringNode(kv[0], kv[1]))
	}
	strTable := verNode("040904B0", nil, 1, strChildren.Bytes())
	stringFileInfo := verNode("StringFileInfo", nil, 1, strTable)

	var translation bytes.Buffer
	binary.Write(&translation, binary.LittleEndian, uint16(0x0409))
	binary.Write(&translation, binary.LittleEndian, uint16(0x04B0))
	varChild := verNode("Translation", translation.Bytes(), 0, nil)
	varFileInfo := verNode("VarFileInfo", nil, 1, varChild)

	var rootChildren bytes.Buffer
	rootChildren.Write(stringFileInfo)
	pad4(&rootChildren)
	rootChildren.Write(varFileInfo)

	return verNode("VS_VERSION_INFO", ffi.Bytes(), 0, rootChildren.Bytes())
}

func verStringNode(key, val string) []byte {
	valW := utf16Bytes(val + "\x00")
	return verNodeRaw(key, valW, uint16(len(valW)/2), 1, nil)
}

func verNode(key string, val []byte, typ uint16, children []byte) []byte {
	return verNodeRaw(key, val, uint16(len(val)), typ, children)
}

func verNodeRaw(key string, val []byte, valLen uint16, typ uint16, children []byte) []byte {
	var body bytes.Buffer
	body.Write(utf16Bytes(key + "\x00"))
	for (6+body.Len())%4 != 0 {
		body.WriteByte(0)
	}
	if len(val) > 0 {
		body.Write(val)
	}
	if len(children) > 0 {
		for (6+body.Len())%4 != 0 {
			body.WriteByte(0)
		}
		body.Write(children)
	}
	totalLen := uint16(6 + body.Len())
	var out bytes.Buffer
	binary.Write(&out, binary.LittleEndian, totalLen)
	binary.Write(&out, binary.LittleEndian, valLen)
	binary.Write(&out, binary.LittleEndian, typ)
	out.Write(body.Bytes())
	return out.Bytes()
}

func utf16Bytes(s string) []byte {
	u := utf16.Encode([]rune(s))
	b := make([]byte, len(u)*2)
	for i, v := range u {
		binary.LittleEndian.PutUint16(b[i*2:], v)
	}
	return b
}

func pad4(buf *bytes.Buffer) {
	for buf.Len()%4 != 0 {
		buf.WriteByte(0)
	}
}

func buildCOFF(machine, relocType uint16, items []resItem) []byte {
	typeMap := make(map[uint32]map[uint32]map[uint32][]byte)
	for _, it := range items {
		if typeMap[it.typeID] == nil {
			typeMap[it.typeID] = make(map[uint32]map[uint32][]byte)
		}
		if typeMap[it.typeID][it.nameID] == nil {
			typeMap[it.typeID][it.nameID] = make(map[uint32][]byte)
		}
		typeMap[it.typeID][it.nameID][it.langID] = it.data
	}
	typeIDs := sortedKeys(typeMap)
	offset := uint32(16 + 8*len(typeIDs))

	nameDirOff := make(map[uint32]uint32)
	for _, tid := range typeIDs {
		nameDirOff[tid] = offset
		offset += uint32(16 + 8*len(typeMap[tid]))
	}
	type nameKey struct{ t, n uint32 }
	langDirOff := make(map[nameKey]uint32)
	for _, tid := range typeIDs {
		for _, nid := range sortedKeys(typeMap[tid]) {
			langDirOff[nameKey{tid, nid}] = offset
			offset += uint32(16 + 8*len(typeMap[tid][nid]))
		}
	}
	type leafKey struct{ t, n, l uint32 }
	var leaves []leafKey
	dataEntryOff := make(map[leafKey]uint32)
	for _, tid := range typeIDs {
		for _, nid := range sortedKeys(typeMap[tid]) {
			for _, lid := range sortedKeys(typeMap[tid][nid]) {
				k := leafKey{tid, nid, lid}
				leaves = append(leaves, k)
				dataEntryOff[k] = offset
				offset += 16
			}
		}
	}
	rawDataOff := make(map[leafKey]uint32)
	for _, k := range leaves {
		if offset%4 != 0 {
			offset += 4 - (offset % 4)
		}
		rawDataOff[k] = offset
		offset += uint32(len(typeMap[k.t][k.n][k.l]))
	}
	if offset%4 != 0 {
		offset += 4 - (offset % 4)
	}

	var rsrc bytes.Buffer
	writeDirHeader := func(idCount uint16) {
		binary.Write(&rsrc, binary.LittleEndian, uint32(0))
		binary.Write(&rsrc, binary.LittleEndian, uint32(0))
		binary.Write(&rsrc, binary.LittleEndian, uint16(0))
		binary.Write(&rsrc, binary.LittleEndian, uint16(0))
		binary.Write(&rsrc, binary.LittleEndian, uint16(0))
		binary.Write(&rsrc, binary.LittleEndian, idCount)
	}
	writeDirHeader(uint16(len(typeIDs)))
	for _, tid := range typeIDs {
		binary.Write(&rsrc, binary.LittleEndian, tid)
		binary.Write(&rsrc, binary.LittleEndian, uint32(0x80000000)|nameDirOff[tid])
	}
	for _, tid := range typeIDs {
		nids := sortedKeys(typeMap[tid])
		writeDirHeader(uint16(len(nids)))
		for _, nid := range nids {
			binary.Write(&rsrc, binary.LittleEndian, nid)
			binary.Write(&rsrc, binary.LittleEndian, uint32(0x80000000)|langDirOff[nameKey{tid, nid}])
		}
	}
	for _, tid := range typeIDs {
		for _, nid := range sortedKeys(typeMap[tid]) {
			lids := sortedKeys(typeMap[tid][nid])
			writeDirHeader(uint16(len(lids)))
			for _, lid := range lids {
				binary.Write(&rsrc, binary.LittleEndian, lid)
				binary.Write(&rsrc, binary.LittleEndian, dataEntryOff[leafKey{tid, nid, lid}])
			}
		}
	}
	var relocs []uint32
	for _, k := range leaves {
		relocs = append(relocs, uint32(rsrc.Len()))
		data := typeMap[k.t][k.n][k.l]
		binary.Write(&rsrc, binary.LittleEndian, rawDataOff[k])
		binary.Write(&rsrc, binary.LittleEndian, uint32(len(data)))
		binary.Write(&rsrc, binary.LittleEndian, uint32(0))
		binary.Write(&rsrc, binary.LittleEndian, uint32(0))
	}
	for _, k := range leaves {
		pad4(&rsrc)
		rsrc.Write(typeMap[k.t][k.n][k.l])
	}
	pad4(&rsrc)
	rsrcBytes := rsrc.Bytes()

	const (
		coffHdrSize = 20
		secHdrSize  = 40
	)
	rawDataPtr := uint32(coffHdrSize + secHdrSize)
	relocPtr := rawDataPtr + uint32(len(rsrcBytes))
	symTabPtr := relocPtr + uint32(len(relocs)*10)

	var coff bytes.Buffer
	binary.Write(&coff, binary.LittleEndian, machine)
	binary.Write(&coff, binary.LittleEndian, uint16(1))
	binary.Write(&coff, binary.LittleEndian, uint32(0))
	binary.Write(&coff, binary.LittleEndian, symTabPtr)
	binary.Write(&coff, binary.LittleEndian, uint32(1))
	binary.Write(&coff, binary.LittleEndian, uint16(0))
	binary.Write(&coff, binary.LittleEndian, uint16(0))

	coff.Write([]byte{'.', 'r', 's', 'r', 'c', 0, 0, 0})
	binary.Write(&coff, binary.LittleEndian, uint32(0))
	binary.Write(&coff, binary.LittleEndian, uint32(0))
	binary.Write(&coff, binary.LittleEndian, uint32(len(rsrcBytes)))
	binary.Write(&coff, binary.LittleEndian, rawDataPtr)
	binary.Write(&coff, binary.LittleEndian, relocPtr)
	binary.Write(&coff, binary.LittleEndian, uint32(0))
	binary.Write(&coff, binary.LittleEndian, uint16(len(relocs)))
	binary.Write(&coff, binary.LittleEndian, uint16(0))
	binary.Write(&coff, binary.LittleEndian, uint32(0x40000040))

	coff.Write(rsrcBytes)

	for _, rvaOff := range relocs {
		binary.Write(&coff, binary.LittleEndian, rvaOff)
		binary.Write(&coff, binary.LittleEndian, uint32(0))
		binary.Write(&coff, binary.LittleEndian, relocType)
	}

	coff.Write([]byte{'.', 'r', 's', 'r', 'c', 0, 0, 0})
	binary.Write(&coff, binary.LittleEndian, uint32(0))
	binary.Write(&coff, binary.LittleEndian, int16(1))
	binary.Write(&coff, binary.LittleEndian, uint16(0))
	coff.WriteByte(3)
	coff.WriteByte(0)

	binary.Write(&coff, binary.LittleEndian, uint32(4))
	return coff.Bytes()
}

func sortedKeys[V any](m map[uint32]V) []uint32 {
	ks := make([]uint32, 0, len(m))
	for k := range m {
		ks = append(ks, k)
	}
	sort.Slice(ks, func(i, j int) bool { return ks[i] < ks[j] })
	return ks
}
