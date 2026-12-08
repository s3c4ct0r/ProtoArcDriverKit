import CoreGraphics
import Foundation
import ImageIO

let side = 1024
let colorSpace = CGColorSpace(name: CGColorSpace.sRGB)!
let canvas = CGContext(data: nil, width: side, height: side, bitsPerComponent: 8,
                       bytesPerRow: 0, space: colorSpace,
                       bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!

func rounded(_ bounds: CGRect, _ radius: CGFloat, _ color: CGColor) {
    let path = CGPath(roundedRect: bounds, cornerWidth: radius, cornerHeight: radius, transform: nil)
    canvas.setFillColor(color)
    canvas.addPath(path)
    canvas.fillPath()
}

rounded(CGRect(x: 86, y: 86, width: 852, height: 852), 185,
        CGColor(red: 0.18, green: 0.31, blue: 0.51, alpha: 1))
rounded(CGRect(x: 250, y: 292, width: 524, height: 420), 67,
        CGColor(red: 0.95, green: 0.98, blue: 1, alpha: 1))
rounded(CGRect(x: 277, y: 319, width: 470, height: 366), 48,
        CGColor(red: 0.23, green: 0.37, blue: 0.58, alpha: 1))
rounded(CGRect(x: 448, y: 358, width: 128, height: 18), 9,
        CGColor(red: 0.70, green: 0.81, blue: 0.95, alpha: 1))

let url = URL(fileURLWithPath: CommandLine.arguments[1]) as CFURL
let destination = CGImageDestinationCreateWithURL(url, "public.png" as CFString, 1, nil)!
CGImageDestinationAddImage(destination, canvas.makeImage()!, nil)
precondition(CGImageDestinationFinalize(destination))
