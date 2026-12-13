(include "../../../lib/zip.ss")

(define RomSet (struct 'RomSet '(program data tiles sprites sound-program samples)))

(define (rom-entry archive name size)
  (let ((bytes (zip:ref archive name)))
    (unless (= size (bytevector-length bytes))
      (error (string-append "Unexpected OutRunners ROM size: " name)))
    bytes))

;; The two bytes from each chip stay together. Offsets in program tables
;; address the interleaved image, not either of the individual ZIP entries.
(define (word-bank archive size names)
  (let* ((stride (* 2 (vector-length names)))
         (bank (make-bytevector (* size (vector-length names)) 0)))
    (let lanes ((lane 0))
      (when (< lane (vector-length names))
        (let ((chip (rom-entry archive (ref names lane) size)))
          (let words ((source 0) (dest (* 2 lane)))
            (when (< source size)
              (setf! bank dest (ref chip source))
              (setf! bank (+ dest 1) (ref chip (+ source 1)))
              (words (+ source 2) (+ dest stride)))))
        (lanes (+ lane 1))))
    bank))

(define (tile-bank archive)
  (let ((even (rom-entry archive "mpr15548.bin" 2097152))
        (odd (rom-entry archive "mpr15549.bin" 2097152))
        (tiles (make-bytevector 4194304 0)))
    (let loop ((source 0) (dest 0))
      (when (< source (bytevector-length even))
        (setf! tiles dest (ref even source))
        (setf! tiles (+ dest 1) (ref odd source))
        (loop (+ source 1) (+ dest 2))))
    tiles))

(define (signed-half value)
  (let ((bits (bitwise-and value 65535)))
    (if (< bits 32768) bits (- bits 65536))))

(define (rom-i8 bytes offset)
  (let ((value (ref bytes offset))) (if (< value 128) value (- value 256))))

(define (rom-u16 bytes offset)
  (+ (ref bytes offset) (* 256 (ref bytes (+ offset 1)))))

(define (rom-u32 bytes offset)
  (+ (rom-u16 bytes offset) (* 65536 (rom-u16 bytes (+ offset 2)))))

(define (rom-text bytes start end)
  (let loop ((pos start) (text ""))
    (if (= pos end)
        text
        (let ((code (ref bytes pos)))
          (unless (and (>= code 32) (<= code 126))
            (error "Expected printable OutRunners text"))
          (loop (+ pos 1) (string-append text (string (integer->char code))))))))

(define (japanese-program path)
  (let* ((program (word-bank (zip:open path) 131072 (vector "epr15616.37" "epr15617.40")))
         (build "Tsukamoto Miyu OUTRUNNERS JAPAN '93.4.21.18:00"))
    ;; The build string at 0x10c is fixed-width, not NUL-terminated.
    (unless (string=? build (rom-text program 268 (+ 268 (string-length build))))
      (error "Expected the Japanese OutRunners program dated 1993-04-21"))
    program))

(define (load-roms japan-path world-path)
  (let* ((program (japanese-program japan-path))
         (shared (zip:open world-path)))
    ;; Sprite banks are in chip-lane order, independent of host endianness.
    (RomSet program
            (word-bank shared 524288 (vector "mpr15538.bin" "mpr15539.bin"))
            (tile-bank shared)
            (vector (word-bank shared 2097152 (vector "mpr15540.bin" "mpr15542.bin"
                                                     "mpr15544.bin" "mpr15546.bin"))
                    (word-bank shared 2097152 (vector "mpr15541.bin" "mpr15543.bin"
                                                     "mpr15545.bin" "mpr15547.bin")))
            (rom-entry shared "epr15550.bin" 524288)
            (vector (rom-entry shared "mpr15551.bin" 2097152)
                    (rom-entry shared "mpr15552.bin" 2097152)))))

(define (car-names program)
  ;; Japan 0x1f38: eight pointers followed by packed names at 0x1f58.
  (let ((names (make-vector 8 #f)))
    (let loop ((index 0) (entry 7992))
      (when (< index 8)
        (let ((start (rom-u32 program entry))
              (limit (if (= index 7) 8124 (rom-u32 program (+ entry 4)))))
          (unless (and (>= start 8024) (< start limit) (<= limit 8124)
                       (= 0 (ref program (- limit 1))))
            (error "Invalid OutRunners car name table"))
          (setf! names index (rom-text program start (- limit 1))))
        (loop (+ index 1) (+ entry 4))))
    names))
