import CoreGraphics
import Foundation
import ImageIO
import UniformTypeIdentifiers

let outputPath = CommandLine.arguments.dropFirst().first ?? "AppIcon.png"
let size = 1024
let colorSpace = CGColorSpaceCreateDeviceRGB()

guard let context = CGContext(
    data: nil,
    width: size,
    height: size,
    bitsPerComponent: 8,
    bytesPerRow: 0,
    space: colorSpace,
    bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue
) else {
    fatalError("Unable to create Hush icon bitmap context")
}

let startColor = CGColor(red: 0.035, green: 0.09, blue: 0.20, alpha: 1)
let endColor = CGColor(red: 0.02, green: 0.31, blue: 0.43, alpha: 1)
guard let gradient = CGGradient(
    colorsSpace: colorSpace,
    colors: [startColor, endColor] as CFArray,
    locations: [0, 1]
) else {
    fatalError("Unable to create Hush icon gradient")
}

context.drawLinearGradient(
    gradient,
    start: CGPoint(x: 0, y: 0),
    end: CGPoint(x: size, y: size),
    options: []
)

func fillRoundedRect(_ rect: CGRect, radius: CGFloat, color: CGColor) {
    let path = CGPath(
        roundedRect: rect,
        cornerWidth: radius,
        cornerHeight: radius,
        transform: nil
    )
    context.addPath(path)
    context.setFillColor(color)
    context.fillPath()
}

let white = CGColor(gray: 1, alpha: 1)
let cyan = CGColor(red: 0.20, green: 0.91, blue: 0.92, alpha: 1)

// A bold geometric H remains legible at small home-screen icon sizes.
fillRoundedRect(CGRect(x: 292, y: 270, width: 112, height: 484), radius: 28, color: white)
fillRoundedRect(CGRect(x: 620, y: 270, width: 112, height: 484), radius: 28, color: white)
fillRoundedRect(CGRect(x: 292, y: 456, width: 440, height: 112), radius: 28, color: white)
fillRoundedRect(CGRect(x: 398, y: 205, width: 228, height: 22), radius: 11, color: cyan)

guard let image = context.makeImage() else {
    fatalError("Unable to render Hush app icon")
}

let outputURL = URL(fileURLWithPath: outputPath)
guard let destination = CGImageDestinationCreateWithURL(
    outputURL as CFURL,
    UTType.png.identifier as CFString,
    1,
    nil
) else {
    fatalError("Unable to create PNG destination at \(outputPath)")
}

CGImageDestinationAddImage(destination, image, nil)
guard CGImageDestinationFinalize(destination) else {
    fatalError("Unable to write Hush app icon PNG to \(outputPath)")
}

print("Generated 1024x1024 Hush app icon at \(outputPath)")
