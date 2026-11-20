// Renders SVGs to PNGs with the system's SVG support: rasterize.swift (IN.svg OUT.png SIZE)...
import AppKit

let args = Array(CommandLine.arguments.dropFirst())
guard args.count % 3 == 0, !args.isEmpty else {
    print("usage: rasterize.swift (IN.svg OUT.png SIZE)...")
    exit(1)
}
for i in stride(from: 0, to: args.count, by: 3) {
    guard let image = NSImage(contentsOfFile: args[i]), let size = Int(args[i + 2]) else {
        print("cannot read \(args[i])")
        exit(1)
    }
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: size, pixelsHigh: size, bitsPerSample: 8,
                               samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB,
                               bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    NSGraphicsContext.current!.imageInterpolation = .high
    image.draw(in: NSRect(x: 0, y: 0, width: size, height: size))
    NSGraphicsContext.restoreGraphicsState()
    try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: args[i + 1]))
}
