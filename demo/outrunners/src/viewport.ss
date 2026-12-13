(define native-raster-width 320)
(define raster-height 224)
(define Viewport (struct 'Viewport '(width inset)))

(define (make-viewport width)
  (let ((extra (- width native-raster-width)))
    (unless (and (>= extra 0) (even? extra))
      (error "OutRunners viewport must contain a centered native raster"))
    (Viewport width (quotient extra 2))))

(define native-viewport (make-viewport native-raster-width))
(define wide-viewport (make-viewport 358))

(define RgbaFrame (struct 'RgbaFrame '(viewport pixels)))

(define (make-rgba-frame viewport)
  (RgbaFrame viewport (make-bytevector (* 4 (ref viewport 'width) raster-height) 0)))

;; Copy the common rectangle without touching columns outside it.
(define (copy-rgba-center! dest source)
  (let* ((dest-viewport (ref dest 'viewport)) (source-viewport (ref source 'viewport))
         (dest-pixels (ref dest 'pixels)) (source-pixels (ref source 'pixels))
         (dest-stride (* 4 (ref dest-viewport 'width))) (source-stride (* 4 (ref source-viewport 'width)))
         (delta (* 4 (- (ref dest-viewport 'inset) (ref source-viewport 'inset))))
         (dest-offset (max 0 delta)) (source-offset (max 0 (- delta)))
         (bytes (min dest-stride source-stride)))
    (let rows ((y 0))
      (when (< y raster-height)
        (let ((start (+ source-offset (* y source-stride))))
          (bytevector-copy! dest-pixels (+ dest-offset (* y dest-stride)) source-pixels start (+ start bytes)))
        (rows (+ y 1))))
    dest))

(define (native-rgba-frame frame)
  (if (= (ref (ref frame 'viewport) 'width) native-raster-width)
      frame
      (copy-rgba-center! (make-rgba-frame native-viewport) frame)))
