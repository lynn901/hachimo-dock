#!/usr/bin/env swift
import AVFoundation
import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let fm = FileManager.default
let rawBase = "https://raw.githubusercontent.com/ai-maker-lab/HachimoDock/main"

let srcDir = "/Users/yuan/.gemini/antigravity-cli/brain/625aa086-4c7a-4958-80c6-8ee2d5fb2670/scratch/hachimo_src"
let uiCompDir = "/Users/yuan/yuan/esp/esp-mosaico-vibe/projects/hachimo_dock/components/app_dock_ui"
let assetsDir = "\(uiCompDir)/ui/assets"

try fm.createDirectory(atPath: srcDir, withIntermediateDirectories: true)
try fm.createDirectory(atPath: assetsDir, withIntermediateDirectories: true)

func download(_ relPath: String, to localName: String) throws -> URL {
    let dst = URL(fileURLWithPath: "\(srcDir)/\(localName)")
    if fm.fileExists(atPath: dst.path),
       let attrs = try? fm.attributesOfItem(atPath: dst.path),
       let size = attrs[.size] as? NSNumber, size.intValue > 1024 {
        return dst
    }
    let urlStr = "\(rawBase)/\(relPath)"
    let proc = Process()
    proc.executableURL = URL(fileURLWithPath: "/usr/bin/curl")
    proc.arguments = ["-fL", "--retry", "3", "-sS", urlStr, "-o", dst.path]
    try proc.run()
    proc.waitUntilExit()
    if proc.terminationStatus != 0 {
        throw NSError(domain: "curl", code: Int(proc.terminationStatus),
                      userInfo: [NSLocalizedDescriptionKey: "Failed downloading \(urlStr)"])
    }
    return dst
}

func loadCGImage(url: URL) throws -> CGImage {
    guard let src = CGImageSourceCreateWithURL(url as CFURL, nil),
          let img = CGImageSourceCreateImageAtIndex(src, 0, nil) else {
        throw NSError(domain: "img", code: 1, userInfo: [NSLocalizedDescriptionKey: "Cannot load \(url.path)"])
    }
    return img
}

func saveJPEG(_ image: CGImage, to url: URL, quality: Double) throws -> Data {
    let data = NSMutableData()
    guard let dest = CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil) else {
        throw NSError(domain: "img", code: 2, userInfo: nil)
    }
    let opts: [CFString: Any] = [
        kCGImageDestinationLossyCompressionQuality: quality,
        kCGImagePropertyJFIFIsProgressive: false,
    ]
    CGImageDestinationAddImage(dest, image, opts as CFDictionary)
    guard CGImageDestinationFinalize(dest) else {
        throw NSError(domain: "img", code: 3, userInfo: nil)
    }
    try (data as Data).write(to: url)
    return data as Data
}

func encodeJPEG(_ image: CGImage, quality: Double) throws -> Data {
    let data = NSMutableData()
    guard let dest = CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil) else {
        throw NSError(domain: "img", code: 2, userInfo: nil)
    }
    let opts: [CFString: Any] = [
        kCGImageDestinationLossyCompressionQuality: quality,
        kCGImagePropertyJFIFIsProgressive: false,
    ]
    CGImageDestinationAddImage(dest, image, opts as CFDictionary)
    guard CGImageDestinationFinalize(dest) else {
        throw NSError(domain: "img", code: 3, userInfo: nil)
    }
    return data as Data
}

func savePNG(_ image: CGImage, to url: URL) throws {
    guard let dest = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil) else {
        throw NSError(domain: "img", code: 4, userInfo: nil)
    }
    CGImageDestinationAddImage(dest, image, nil)
    guard CGImageDestinationFinalize(dest) else {
        throw NSError(domain: "img", code: 5, userInfo: nil)
    }
}

func cropAndResizeOpaque(_ src: CGImage, cropRect: CGRect, outW: Int, outH: Int) throws -> CGImage {
    guard let cropped = src.cropping(to: cropRect) else {
        throw NSError(domain: "img", code: 6, userInfo: nil)
    }
    let cs = CGColorSpaceCreateDeviceRGB()
    guard let ctx = CGContext(data: nil, width: outW, height: outH, bitsPerComponent: 8, bytesPerRow: 0,
                              space: cs, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else {
        throw NSError(domain: "img", code: 7, userInfo: nil)
    }
    ctx.interpolationQuality = .high
    ctx.setFillColor(red: 0, green: 0, blue: 0, alpha: 1)
    ctx.fill(CGRect(x: 0, y: 0, width: outW, height: outH))
    ctx.draw(cropped, in: CGRect(x: 0, y: 0, width: outW, height: outH))
    guard let out = ctx.makeImage() else {
        throw NSError(domain: "img", code: 8, userInfo: nil)
    }
    return out
}

func resizeRGBA(_ src: CGImage, outW: Int, outH: Int) throws -> CGImage {
    let cs = CGColorSpaceCreateDeviceRGB()
    guard let ctx = CGContext(data: nil, width: outW, height: outH, bitsPerComponent: 8, bytesPerRow: 0,
                              space: cs, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else {
        throw NSError(domain: "img", code: 9, userInfo: nil)
    }
    ctx.interpolationQuality = .high
    ctx.clear(CGRect(x: 0, y: 0, width: outW, height: outH))
    ctx.draw(src, in: CGRect(x: 0, y: 0, width: outW, height: outH))
    guard let out = ctx.makeImage() else {
        throw NSError(domain: "img", code: 10, userInfo: nil)
    }
    return out
}

func aspectFitBlack(_ src: CGImage, outW: Int, outH: Int) throws -> CGImage {
    let cs = CGColorSpaceCreateDeviceRGB()
    guard let ctx = CGContext(data: nil, width: outW, height: outH, bitsPerComponent: 8, bytesPerRow: 0,
                              space: cs, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else {
        throw NSError(domain: "img", code: 11, userInfo: nil)
    }
    ctx.interpolationQuality = .high
    ctx.setFillColor(red: 0, green: 0, blue: 0, alpha: 1)
    ctx.fill(CGRect(x: 0, y: 0, width: outW, height: outH))

    let sw = Double(src.width)
    let sh = Double(src.height)
    let scale = min(Double(outW) / sw, Double(outH) / sh)
    let dw = round(sw * scale)
    let dh = round(sh * scale)
    let dx = floor((Double(outW) - dw) / 2.0)
    let dy = floor((Double(outH) - dh) / 2.0)
    ctx.draw(src, in: CGRect(x: dx, y: dy, width: dw, height: dh))
    guard let out = ctx.makeImage() else {
        throw NSError(domain: "img", code: 12, userInfo: nil)
    }
    return out
}

func aspectFitWalkOffBlack(_ src: CGImage, outW: Int, outH: Int, frameIdx: Int, totalFrames: Int) throws -> CGImage {
    let cs = CGColorSpaceCreateDeviceRGB()
    guard let ctx = CGContext(data: nil, width: outW, height: outH, bitsPerComponent: 8, bytesPerRow: 0,
                              space: cs, bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else {
        throw NSError(domain: "img", code: 13, userInfo: nil)
    }
    ctx.interpolationQuality = .high
    ctx.setFillColor(red: 0, green: 0, blue: 0, alpha: 1)
    ctx.fill(CGRect(x: 0, y: 0, width: outW, height: outH))

    let sw = Double(src.width)
    let sh = Double(src.height)
    let scale = min(Double(outW) / sw, Double(outH) / sh)
    let dw = round(sw * scale)
    let dh = round(sh * scale)
    let baseDx = floor((Double(outW) - dw) / 2.0)
    let baseDy = floor((Double(outH) - dh) / 2.0)

    let t = Double(frameIdx) / Double(max(1, totalFrames - 1))
    let shiftX = -Double(outW) * (t * t)
    let fadeStart = totalFrames / 2
    let alpha = (frameIdx > fadeStart)
        ? max(0.0, 1.0 - Double(frameIdx - fadeStart) / Double(max(1, totalFrames - 1 - fadeStart)))
        : 1.0
    if alpha > 0.0 {
        ctx.saveGState()
        ctx.setAlpha(CGFloat(alpha))
        ctx.draw(src, in: CGRect(x: baseDx + shiftX, y: baseDy, width: dw, height: dh))
        ctx.restoreGState()
    }
    guard let out = ctx.makeImage() else {
        throw NSError(domain: "img", code: 14, userInfo: nil)
    }
    return out
}

print("1) Processing static HD widget backgrounds & wooden fish sprites...")
let tomatoUrl = try download("pc/builtin-clawpkgs/tomato-clock/assets/background.png", to: "tomato_bg.png")
let pcUrl = try download("pc/builtin-clawpkgs/computer-status/assets/background.png", to: "pc_bg.png")
let answerUrl = try download("pc/builtin-clawpkgs/answer-book/assets/background.png", to: "answer_bg.png")
let bodyUrl = try download("pc/public/instruments/wooden-fish/body.png", to: "wooden_body.png")
let malletUrl = try download("pc/public/instruments/wooden-fish/mallet.png", to: "wooden_mallet.png")

let tomatoImg = try loadCGImage(url: tomatoUrl)
let pcImg = try loadCGImage(url: pcUrl)
let answerImg = try loadCGImage(url: answerUrl)
let bodyImg = try loadCGImage(url: bodyUrl)
let malletImg = try loadCGImage(url: malletUrl)

_ = try saveJPEG(cropAndResizeOpaque(tomatoImg, cropRect: CGRect(x: 140, y: 0, width: 480, height: 480), outW: 480, outH: 480),
                 to: URL(fileURLWithPath: "\(assetsDir)/bg_tomato.jpg"), quality: 0.86)
_ = try saveJPEG(cropAndResizeOpaque(pcImg, cropRect: CGRect(x: 160, y: 0, width: 480, height: 480), outW: 480, outH: 480),
                 to: URL(fileURLWithPath: "\(assetsDir)/bg_pc.jpg"), quality: 0.86)
_ = try saveJPEG(cropAndResizeOpaque(answerImg, cropRect: CGRect(x: 0, y: 0, width: 480, height: 480), outW: 480, outH: 480),
                 to: URL(fileURLWithPath: "\(assetsDir)/bg_answer.jpg"), quality: 0.86)
try savePNG(resizeRGBA(bodyImg, outW: 256, outH: 192), to: URL(fileURLWithPath: "\(assetsDir)/wooden_body.png"))
try savePNG(resizeRGBA(malletImg, outW: 144, outH: 144), to: URL(fileURLWithPath: "\(assetsDir)/wooden_mallet.png"))

print("2) Downloading & extracting 10 original Westie terrier MP4 clips (36 frames / 3.0s each @ 448x256)...")
let clips: [(id: String, file: String)] = [
    ("idle", "idle.daydreaming.mp4"),
    ("thinking", "working.thinking.mp4"),
    ("working", "working.typing.mp4"),
    ("waiting", "waiting_user.mp4"),
    ("done", "done.mp4"),
    ("error", "error.mp4"),
    ("sleep", "idle.reading.mp4"),
    ("lick", "touch.lick.mp4"),
    ("welcome", "welcome.mp4"),
    ("leave", "idle.wandering.mp4"),
]
let framesPerClip = 18
let petW = 448
let petH = 256

var allClipFrames: [[Data]] = []

for (cIdx, clip) in clips.enumerated() {
    let mp4Url = try download("pc/public/terrier-clips/\(clip.file)", to: clip.file)
    let asset = AVURLAsset(url: mp4Url)
    let durationSec = max(0.2, CMTimeGetSeconds(asset.duration))
    let gen = AVAssetImageGenerator(asset: asset)
    gen.appliesPreferredTrackTransform = true
    gen.requestedTimeToleranceBefore = .zero
    gen.requestedTimeToleranceAfter = .zero

    let windowSec = 3.0
    let startSec = min(0.5, max(0.0, durationSec - windowSec))
    let spanSec = min(windowSec, max(0.2, durationSec - startSec - 0.05))

    var frames: [Data] = []
    for fIdx in 0..<framesPerClip {
        let t = startSec + (Double(fIdx) / Double(max(1, framesPerClip - 1))) * spanSec
        let cm = CMTime(seconds: min(durationSec - 0.04, max(0.0, t)), preferredTimescale: 600)
        var actual = CMTime.zero
        let cg = try gen.copyCGImage(at: cm, actualTime: &actual)
        let fitted = (clip.id == "leave")
            ? try aspectFitWalkOffBlack(cg, outW: petW, outH: petH, frameIdx: fIdx, totalFrames: framesPerClip)
            : try aspectFitBlack(cg, outW: petW, outH: petH)
        let jpg = try encodeJPEG(fitted, quality: 0.76)
        frames.append(jpg)
        if cIdx == 0 && fIdx == 0 {
            try jpg.write(to: URL(fileURLWithPath: "\(assetsDir)/pet_idle_0.jpg"))
        }
        if cIdx == 2 && fIdx == 4 {
            try jpg.write(to: URL(fileURLWithPath: "\(srcDir)/sample_working_4.jpg"))
        }
    }
    let clipBytes = frames.reduce(0) { $0 + $1.count }
    print("   [\(cIdx)] \(clip.file): \(frames.count) frames, \(clipBytes) bytes (\(clipBytes / frames.count) B/frame avg)")
    allClipFrames.append(frames)
}

print("3) Generating pet_frames_data.h and pet_frames_data.c...")
let headerText = """
// SPDX-License-Identifier: Apache-2.0
// Auto-generated from original ai-maker-lab/HachimoDock terrier-clips assets.

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PET_CLIP_COUNT 10u
#define PET_FRAMES_PER_CLIP 18u

enum {
    PET_CLIP_IDLE = 0,
    PET_CLIP_THINKING = 1,
    PET_CLIP_WORKING = 2,
    PET_CLIP_WAITING = 3,
    PET_CLIP_DONE = 4,
    PET_CLIP_ERROR = 5,
    PET_CLIP_SLEEP = 6,
    PET_CLIP_LICK = 7,
    PET_CLIP_WELCOME = 8,
    PET_CLIP_LEAVE = 9,
};

typedef struct {
    const uint8_t *data;
    uint32_t size;
} pet_frame_t;

const pet_frame_t *pet_frames_get(uint8_t clip_id, uint8_t frame_idx);

#ifdef __cplusplus
}
#endif
"""
try headerText.write(toFile: "\(uiCompDir)/include/pet_frames_data.h", atomically: true, encoding: .utf8)

var cOut = """
// SPDX-License-Identifier: Apache-2.0
// Auto-generated JPEG frame sequences from original ai-maker-lab/HachimoDock terrier-clips.

#include "pet_frames_data.h"

"""
var totalJpgBytes = 0
for cIdx in 0..<clips.count {
    for fIdx in 0..<framesPerClip {
        let data = allClipFrames[cIdx][fIdx]
        totalJpgBytes += data.count
        cOut += "static const uint8_t s_f_\(cIdx)_\(fIdx)[\(data.count)] = {\n"
        var col = 0
        for (idx, b) in data.enumerated() {
            if col == 0 { cOut += "    " }
            cOut += String(format: "0x%02x", b)
            if idx + 1 < data.count { cOut += "," }
            col += 1
            if col == 16 || idx + 1 == data.count {
                cOut += "\n"
                col = 0
            }
        }
        cOut += "};\n"
    }
}

cOut += "\nstatic const pet_frame_t s_table[PET_CLIP_COUNT][PET_FRAMES_PER_CLIP] = {\n"
for cIdx in 0..<clips.count {
    cOut += "    {\n"
    for fIdx in 0..<framesPerClip {
        let cnt = allClipFrames[cIdx][fIdx].count
        cOut += "        {s_f_\(cIdx)_\(fIdx), \(cnt)u},\n"
    }
    cOut += "    },\n"
}
cOut += """
};

const pet_frame_t *pet_frames_get(uint8_t clip_id, uint8_t frame_idx)
{
    if (clip_id >= PET_CLIP_COUNT || frame_idx >= PET_FRAMES_PER_CLIP) {
        return &s_table[0][0];
    }
    return &s_table[clip_id][frame_idx];
}
"""

try cOut.write(toFile: "\(uiCompDir)/pet_frames_data.c", atomically: true, encoding: .utf8)
print("Done! Total JPEG sequence payload: \(totalJpgBytes) bytes (\(Double(totalJpgBytes) / 1024.0) KiB)")
