import AppKit
import Foundation

let outputPath = CommandLine.arguments.dropFirst().first ?? "AppIcon.png"
let size = 1024
let canvas = NSImage(size: NSSize(width: size, height: size))

canvas.lockFocus()
defer { canvas.unlockFocus() }

let bounds = NSRect(x: 0, y: 0, width: size, height: size)
let background = NSBezierPath(roundedRect: bounds, xRadius: 190, yRadius: 190)
NSGradient(colors: [
    NSColor(calibratedRed: 0.035, green: 0.09, blue: 0.20, alpha: 1),
    NSColor(calibratedRed: 0.02, green: 0.31, blue: 0.43, alpha: 1)
])!.draw(in: background, angle: 45)

let letter = "H"
let font = NSFont.systemFont(ofSize: 570, weight: .heavy)
let attributes: [NSAttributedString.Key: Any] = [
    .font: font,
    .foregroundColor: NSColor.white
]
let textSize = letter.size(withAttributes: attributes)
let textRect = NSRect(
    x: (CGFloat(size) - textSize.width) / 2,
    y: (CGFloat(size) - textSize.height) / 2 - 18,
    width: textSize.width,
    height: textSize.height
)
letter.draw(in: textRect, withAttributes: attributes)

let accent = NSBezierPath(roundedRect: NSRect(x: 330, y: 205, width: 364, height: 24), xRadius: 12, yRadius: 12)
NSColor(calibratedRed: 0.20, green: 0.91, blue: 0.92, alpha: 1).setFill()
accent.fill()

guard
    let tiff = canvas.tiffRepresentation,
    let bitmap = NSBitmapImageRep(data: tiff),
    let png = bitmap.representation(using: .png, properties: [:])
else {
    fatalError("Unable to render Hush app icon")
}

try png.write(to: URL(fileURLWithPath: outputPath))
print("Generated 1024x1024 Hush app icon at \(outputPath)")
