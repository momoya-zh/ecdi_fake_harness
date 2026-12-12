// read_image.go —— 只读图片读取工具（PNG / JPEG / GIF / WebP）。
//
// 零第三方依赖：纯 Go 标准库（image / image/png / image/jpeg / image/gif / encoding/base64）。
// 安全与防爆：
//   1. resolveInWorkspace 钉死工作区边界（含 symlink/junction 逃逸）；
//   2. 文件读取上限 20MB，像素上限 40MP（image.DecodeConfig 先验尺寸，防解压炸弹）；
//   3. 超出 max_dimension（默认 1568）或 3MB 传输上限时自动等比缩放并压缩，
//      保证 Anthropic（5MB base64 上限）等端点可稳定接收；
//   4. base64 仅在内存 chatMessage.Images 流转，不落 .context.jsonl。

package main

import (
	"bytes"
	"encoding/base64"
	"fmt"
	"image"
	"image/color"
	"image/draw"
	_ "image/gif"
	"image/jpeg"
	"image/png"
	"io"
	"os"
	"path/filepath"
	"strings"
)

const (
	readImageMaxFileBytes    = 20 << 20   // 20 MiB 原始文件读取上限
	readImageMaxEncodedBytes = 3 << 20    // 3 MiB 原始编码上限（base64 后约 4 MiB < Anthropic 5 MiB）
	readImageMaxPixels       = 40_000_000 // 40 MP 解压炸弹防护
	readImageDefaultMaxDim   = 1568
	readImageMinMaxDim       = 256
	readImageMaxMaxDim       = 2048
	maxPromptImages          = 4
)

// chatImage = 挂在消息上的内存态图片载荷（json:"-"，不进 .context.jsonl）。
type chatImage struct {
	MIMEType   string `json:"-"`
	Base64Data string `json:"-"`
	Path       string `json:"-"`
	Width      int    `json:"-"`
	Height     int    `json:"-"`
	OrigWidth  int    `json:"-"`
	OrigHeight int    `json:"-"`
	RawBytes   int    `json:"-"`
	Resized    bool   `json:"-"`
	Detail     string `json:"-"`
}

func (img chatImage) DataURL() string {
	return fmt.Sprintf("data:%s;base64,%s", img.MIMEType, img.Base64Data)
}

func detectImageMIME(data []byte) string {
	if len(data) >= 8 && bytes.Equal(data[:8], []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a}) {
		return "image/png"
	}
	if len(data) >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff {
		return "image/jpeg"
	}
	if len(data) >= 6 && (string(data[:6]) == "GIF87a" || string(data[:6]) == "GIF89a") {
		return "image/gif"
	}
	if len(data) >= 12 && string(data[:4]) == "RIFF" && string(data[8:12]) == "WEBP" {
		return "image/webp"
	}
	return ""
}

func looksLikeSVG(data []byte, path string) bool {
	if strings.EqualFold(filepath.Ext(path), ".svg") {
		return true
	}
	n := len(data)
	if n > 512 {
		n = 512
	}
	head := strings.ToLower(strings.TrimSpace(string(data[:n])))
	return strings.Contains(head, "<svg")
}

func parseWebPDimensions(b []byte) (w, h int, ok bool) {
	if len(b) < 25 || string(b[:4]) != "RIFF" || string(b[8:12]) != "WEBP" {
		return 0, 0, false
	}
	chunk := string(b[12:16])
	switch chunk {
	case "VP8 ":
		if len(b) < 30 || b[23] != 0x9d || b[24] != 0x01 || b[25] != 0x2a {
			return 0, 0, false
		}
		w = int(b[26]) | (int(b[27]&0x3f) << 8)
		h = int(b[28]) | (int(b[29]&0x3f) << 8)
		return w, h, w > 0 && h > 0
	case "VP8L":
		if len(b) < 25 || b[20] != 0x2f {
			return 0, 0, false
		}
		bits := uint32(b[21]) | uint32(b[22])<<8 | uint32(b[23])<<16 | uint32(b[24])<<24
		w = int(bits&0x3fff) + 1
		h = int((bits>>14)&0x3fff) + 1
		return w, h, w > 0 && h > 0
	case "VP8X":
		if len(b) < 30 {
			return 0, 0, false
		}
		w = (int(b[24]) | int(b[25])<<8 | int(b[26])<<16) + 1
		h = (int(b[27]) | int(b[28])<<8 | int(b[29])<<16) + 1
		return w, h, w > 0 && h > 0
	default:
		return 0, 0, false
	}
}

func estimateImageTokens(img chatImage) int {
	if img.Detail == "low" {
		return 256
	}
	if img.Width > 0 && img.Height > 0 {
		t := (img.Width*img.Height + 749) / 750
		if t < 256 {
			return 256
		}
		return t
	}
	t := img.RawBytes / 200
	if t < 512 {
		return 512
	}
	if t > 4096 {
		return 4096
	}
	return t
}

func formatHumanBytes(n int64) string {
	switch {
	case n < 1024:
		return fmt.Sprintf("%d B", n)
	case n < 1024*1024:
		return fmt.Sprintf("%.1f KB", float64(n)/1024)
	default:
		return fmt.Sprintf("%.2f MB", float64(n)/(1024*1024))
	}
}

func toNRGBA(src image.Image) *image.NRGBA {
	if n, ok := src.(*image.NRGBA); ok {
		return n
	}
	b := src.Bounds()
	dst := image.NewNRGBA(image.Rect(0, 0, b.Dx(), b.Dy()))
	draw.Draw(dst, dst.Bounds(), src, b.Min, draw.Src)
	return dst
}

// resizeImageArea：面积加权缩放（box/area filter），避免高分截图缩小时出现锯齿与暗边。
func resizeImageArea(src image.Image, dstW, dstH int) *image.NRGBA {
	nrgba := toNRGBA(src)
	sb := nrgba.Bounds()
	srcW, srcH := sb.Dx(), sb.Dy()
	if dstW <= 0 {
		dstW = 1
	}
	if dstH <= 0 {
		dstH = 1
	}
	if dstW == srcW && dstH == srcH {
		return nrgba
	}

	dst := image.NewNRGBA(image.Rect(0, 0, dstW, dstH))
	scaleX := float64(srcW) / float64(dstW)
	scaleY := float64(srcH) / float64(dstH)

	for dy := 0; dy < dstH; dy++ {
		fy0 := float64(dy) * scaleY
		fy1 := float64(dy+1) * scaleY
		y0 := int(fy0)
		y1 := int(fy1)
		if float64(y1) == fy1 && y1 > y0 {
			y1--
		}
		if y0 < 0 {
			y0 = 0
		}
		if y1 >= srcH {
			y1 = srcH - 1
		}

		for dx := 0; dx < dstW; dx++ {
			fx0 := float64(dx) * scaleX
			fx1 := float64(dx+1) * scaleX
			x0 := int(fx0)
			x1 := int(fx1)
			if float64(x1) == fx1 && x1 > x0 {
				x1--
			}
			if x0 < 0 {
				x0 = 0
			}
			if x1 >= srcW {
				x1 = srcW - 1
			}

			var sumA, sumR, sumG, sumB, sumW float64
			for sy := y0; sy <= y1; sy++ {
				wy := 1.0
				if float64(sy) < fy0 {
					wy -= fy0 - float64(sy)
				}
				if float64(sy+1) > fy1 {
					wy -= float64(sy+1) - fy1
				}
				if wy <= 0 {
					continue
				}
				rowOff := (sb.Min.Y + sy - nrgba.Rect.Min.Y) * nrgba.Stride
				for sx := x0; sx <= x1; sx++ {
					wx := 1.0
					if float64(sx) < fx0 {
						wx -= fx0 - float64(sx)
					}
					if float64(sx+1) > fx1 {
						wx -= float64(sx+1) - fx1
					}
					if wx <= 0 {
						continue
					}
					w := wx * wy
					off := rowOff + (sb.Min.X+sx-nrgba.Rect.Min.X)*4
					r := float64(nrgba.Pix[off])
					g := float64(nrgba.Pix[off+1])
					b := float64(nrgba.Pix[off+2])
					a := float64(nrgba.Pix[off+3])
					wa := w * (a / 255.0)
					sumR += r * wa
					sumG += g * wa
					sumB += b * wa
					sumA += a * w
					sumW += w
				}
			}

			var outR, outG, outB, outA uint8
			if sumW > 0 {
				avgA := sumA / sumW
				if avgA > 0 {
					alphaNorm := avgA / 255.0 * sumW
					outR = clampUint8(sumR / alphaNorm)
					outG = clampUint8(sumG / alphaNorm)
					outB = clampUint8(sumB / alphaNorm)
					outA = clampUint8(avgA)
				}
			}
			dst.SetNRGBA(dx, dy, color.NRGBA{R: outR, G: outG, B: outB, A: outA})
		}
	}
	return dst
}

func clampUint8(v float64) uint8 {
	if v <= 0 {
		return 0
	}
	if v >= 255 {
		return 255
	}
	return uint8(v + 0.5)
}

func imageIsOpaque(img image.Image) bool {
	if op, ok := img.(interface{ Opaque() bool }); ok {
		return op.Opaque()
	}
	b := img.Bounds()
	for y := b.Min.Y; y < b.Max.Y; y++ {
		for x := b.Min.X; x < b.Max.X; x++ {
			_, _, _, a := img.At(x, y).RGBA()
			if a < 0xffff {
				return false
			}
		}
	}
	return true
}

func flattenOnWhite(src image.Image) *image.RGBA {
	b := src.Bounds()
	dst := image.NewRGBA(image.Rect(0, 0, b.Dx(), b.Dy()))
	draw.Draw(dst, dst.Bounds(), image.NewUniform(color.White), image.Point{}, draw.Src)
	draw.Draw(dst, dst.Bounds(), src, b.Min, draw.Over)
	return dst
}

func fitDimensions(w, h, maxDim int) (int, int) {
	if w <= maxDim && h <= maxDim {
		return w, h
	}
	if w >= h {
		dstW := maxDim
		dstH := int(float64(h) * float64(maxDim) / float64(w))
		if dstH < 1 {
			dstH = 1
		}
		return dstW, dstH
	}
	dstH := maxDim
	dstW := int(float64(w) * float64(maxDim) / float64(h))
	if dstW < 1 {
		dstW = 1
	}
	return dstW, dstH
}

func encodeResizedImage(src image.Image, origMIME string, maxDim int) (outBytes []byte, outMIME string, outW, outH int, err error) {
	sb := src.Bounds()
	origW, origH := sb.Dx(), sb.Dy()
	dstW, dstH := fitDimensions(origW, origH, maxDim)
	cur := resizeImageArea(src, dstW, dstH)

	if (origMIME == "image/png" || origMIME == "image/gif") && !imageIsOpaque(cur) {
		var buf bytes.Buffer
		if err := png.Encode(&buf, cur); err == nil && buf.Len() <= readImageMaxEncodedBytes {
			return buf.Bytes(), "image/png", dstW, dstH, nil
		}
	}

	encodeJPEG := func(img image.Image, q int) ([]byte, error) {
		var target image.Image = img
		if !imageIsOpaque(img) {
			target = flattenOnWhite(img)
		}
		var buf bytes.Buffer
		if err := jpeg.Encode(&buf, target, &jpeg.Options{Quality: q}); err != nil {
			return nil, err
		}
		return buf.Bytes(), nil
	}

	for _, q := range []int{85, 70} {
		b, err := encodeJPEG(cur, q)
		if err != nil {
			return nil, "", 0, 0, err
		}
		if len(b) <= readImageMaxEncodedBytes {
			return b, "image/jpeg", dstW, dstH, nil
		}
	}

	for round := 0; round < 2; round++ {
		dstW = int(float64(dstW) * 0.75)
		dstH = int(float64(dstH) * 0.75)
		if dstW < 1 {
			dstW = 1
		}
		if dstH < 1 {
			dstH = 1
		}
		cur = resizeImageArea(cur, dstW, dstH)
		b, err := encodeJPEG(cur, 65)
		if err != nil {
			return nil, "", 0, 0, err
		}
		if len(b) <= readImageMaxEncodedBytes {
			return b, "image/jpeg", dstW, dstH, nil
		}
	}

	return nil, "", 0, 0, fmt.Errorf("图片压缩后仍超过 %s 传输上限", formatHumanBytes(readImageMaxEncodedBytes))
}

func loadWorkspaceImage(root, p string, maxDim int, detail string) (chatImage, int64, error) {
	if maxDim <= 0 {
		maxDim = readImageDefaultMaxDim
	}
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return chatImage{}, 0, err
	}
	st, err := os.Stat(abs)
	if err != nil {
		return chatImage{}, 0, fmt.Errorf("文件不可访问：%v", err)
	}
	if st.IsDir() {
		return chatImage{}, 0, fmt.Errorf("path 是目录，read_image 只读图片文件（列目录用 list_dir）")
	}
	if st.Size() == 0 {
		return chatImage{}, 0, fmt.Errorf("图片文件为空（0 字节）")
	}
	if st.Size() > readImageMaxFileBytes {
		return chatImage{}, 0, fmt.Errorf("图片文件过大（%s，上限 %s）",
			formatHumanBytes(st.Size()), formatHumanBytes(readImageMaxFileBytes))
	}

	f, err := os.Open(abs)
	if err != nil {
		return chatImage{}, 0, fmt.Errorf("打开失败：%v", err)
	}
	defer f.Close()

	raw, err := io.ReadAll(io.LimitReader(f, readImageMaxFileBytes+1))
	if err != nil {
		return chatImage{}, 0, fmt.Errorf("读取失败：%v", err)
	}
	if len(raw) > readImageMaxFileBytes {
		return chatImage{}, 0, fmt.Errorf("图片文件过大（超过 %s 上限）",
			formatHumanBytes(readImageMaxFileBytes))
	}

	origMIME := detectImageMIME(raw)
	if origMIME == "" {
		if looksLikeSVG(raw, abs) {
			return chatImage{}, 0, fmt.Errorf("SVG 是文本矢量文件，请改用 read_file 工具读取")
		}
		return chatImage{}, 0, fmt.Errorf("不支持的图片格式或文件不是有效图片（支持 PNG / JPEG / GIF / WebP）")
	}

	relPath := filepath.ToSlash(p)
	if rel, rerr := filepath.Rel(filepath.Clean(root), abs); rerr == nil && rel != "" {
		relPath = filepath.ToSlash(rel)
	}

	var sendBytes []byte
	sendMIME := origMIME
	var sendW, sendH, origW, origH int
	resized := false

	if origMIME == "image/webp" {
		if w, h, ok := parseWebPDimensions(raw); ok {
			origW, origH = w, h
			sendW, sendH = w, h
		}
		if len(raw) > readImageMaxEncodedBytes {
			return chatImage{}, 0, fmt.Errorf("WebP 图片过大（%s，超过 %s 传输上限且暂不支持自动缩放）",
				formatHumanBytes(int64(len(raw))), formatHumanBytes(readImageMaxEncodedBytes))
		}
		sendBytes = raw
	} else {
		cfg, _, err := image.DecodeConfig(bytes.NewReader(raw))
		if err != nil {
			return chatImage{}, 0, fmt.Errorf("图片头损坏或无法解析：%v", err)
		}
		if cfg.Width <= 0 || cfg.Height <= 0 {
			return chatImage{}, 0, fmt.Errorf("图片尺寸无效")
		}
		if int64(cfg.Width)*int64(cfg.Height) > readImageMaxPixels {
			return chatImage{}, 0, fmt.Errorf("图片像素过高（%dx%d，超过 %d 像素安全上限）",
				cfg.Width, cfg.Height, readImageMaxPixels)
		}
		origW, origH = cfg.Width, cfg.Height
		if origW <= maxDim && origH <= maxDim && len(raw) <= readImageMaxEncodedBytes {
			sendBytes = raw
			sendW, sendH = origW, origH
		} else {
			img, _, err := image.Decode(bytes.NewReader(raw))
			if err != nil {
				return chatImage{}, 0, fmt.Errorf("图片解码失败：%v", err)
			}
			outB, outM, ow, oh, err := encodeResizedImage(img, origMIME, maxDim)
			if err != nil {
				return chatImage{}, 0, err
			}
			sendBytes = outB
			sendMIME = outM
			sendW, sendH = ow, oh
			resized = true
		}
	}

	b64 := base64.StdEncoding.EncodeToString(sendBytes)
	ci := chatImage{
		MIMEType:   sendMIME,
		Base64Data: b64,
		Path:       relPath,
		Width:      sendW,
		Height:     sendH,
		OrigWidth:  origW,
		OrigHeight: origH,
		RawBytes:   len(sendBytes),
		Resized:    resized,
		Detail:     detail,
	}
	return ci, int64(len(raw)), nil
}

func toolReadImage(args map[string]any, root string) toolResult {
	p, _ := args["path"].(string)
	if strings.TrimSpace(p) == "" {
		return toolResult{OK: false, Output: "read_image 缺少 path 参数"}
	}

	maxDim, hasMaxDim, okMaxDim := intArg(args, "max_dimension")
	if !okMaxDim {
		return toolResult{OK: false, Output: "max_dimension 必须是整数"}
	}
	if !hasMaxDim {
		maxDim = readImageDefaultMaxDim
	} else {
		if maxDim < readImageMinMaxDim {
			maxDim = readImageMinMaxDim
		}
		if maxDim > readImageMaxMaxDim {
			maxDim = readImageMaxMaxDim
		}
	}

	detail := ""
	if rawDetail, exists := args["detail"]; exists && rawDetail != nil {
		s, ok := rawDetail.(string)
		if !ok {
			return toolResult{OK: false, Output: "detail 必须是字符串（auto / low / high）"}
		}
		detail = strings.ToLower(strings.TrimSpace(s))
		switch detail {
		case "", "auto", "low", "high":
		default:
			return toolResult{OK: false, Output: fmt.Sprintf("无效的 detail 值 %q（可用：auto / low / high）", s)}
		}
	}

	ci, origBytes, err := loadWorkspaceImage(root, p, maxDim, detail)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}

	var outText string
	if ci.Resized {
		outText = fmt.Sprintf("[已读取图片] path=%s | 格式=%s | 发送尺寸=%dx%d（原图 %dx%d，已等比缩放） | 大小=%s（原文件 %s）",
			ci.Path, ci.MIMEType, ci.Width, ci.Height, ci.OrigWidth, ci.OrigHeight,
			formatHumanBytes(int64(ci.RawBytes)), formatHumanBytes(origBytes))
	} else if ci.Width > 0 && ci.Height > 0 {
		outText = fmt.Sprintf("[已读取图片] path=%s | 格式=%s | 尺寸=%dx%d | 大小=%s",
			ci.Path, ci.MIMEType, ci.Width, ci.Height, formatHumanBytes(int64(ci.RawBytes)))
	} else {
		outText = fmt.Sprintf("[已读取图片] path=%s | 格式=%s | 大小=%s",
			ci.Path, ci.MIMEType, formatHumanBytes(int64(ci.RawBytes)))
	}

	return toolResult{
		OK:     true,
		Output: outText,
		Images: []chatImage{ci},
	}
}
