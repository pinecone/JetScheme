;; Each output owns a 16-byte LCD row. Replacing it leaves previous
;; interrupt samples intact. The first two glyphs have an independent
;; three-walk clock; 0x1966e changes their pointer, not that clock.
(define GridPanel (struct 'GridPanel '(row sequence remaining command scroll scroll-delay draining? launched?)))

(define (make-grid-panel)
  (GridPanel 'unresolved #f 3 #f #f 0 #f #f))

;; 0x18e2c suspends the time writer while +0xf44 is nonzero. After
;; the terminator the same field counts spaces, not a ROM address.
(define (scroll-grid-panel! panel program row text)
  (let ((old (ref panel 'row)))
    (define (shift! code)
      (unless text
        (let loop ((index 2))
          (when (< index 15)
            (setf! row index (ref old (+ index 1)))
            (loop (+ index 1)))))
      (setf! row 15 (if (= code 96) 7 code))
      (setf! panel 'scroll-delay 5))
    (when text
      (setf! panel 'scroll text)
      (setf! panel 'scroll-delay 0)
      (setf! panel 'draining? #f))
    (when (ref panel 'scroll)
      (if (zero? (ref panel 'scroll-delay))
          (if (ref panel 'draining?)
              (shift! 32)
              (let ((address (ref panel 'scroll)))
                (shift! (ref program address))
                (setf! panel 'scroll (+ address 1))))
          (let loop ((index 2))
            (when (< index 16)
              (setf! row index (ref old index))
              (loop (+ index 1)))))
      (setf! panel 'scroll-delay (- (ref panel 'scroll-delay) 1))
      (when (zero? (ref panel 'scroll-delay))
        (cond ((ref panel 'draining?)
               (let ((remaining (- (ref panel 'scroll) 1)))
                 (setf! panel 'scroll (and (positive? remaining) remaining))))
              ((zero? (ref program (ref panel 'scroll)))
               ;; 0x18d23 falls through to the first blank immediately.
               (setf! panel 'draining? #t)
               (setf! panel 'scroll 14)
               (shift! 32)
               (setf! panel 'scroll-delay 4)))))))

;; 0x18ef8..0x18f4f: post-radio LCD elapsed time page ("Time:  M'SS\"HH").
(define (write-lcd-time-page! program row elapsed)
  (let ((time (quotient elapsed 10)))
    (let loop ((i 0))
      (when (< i 14)
        (setf! row (+ i 2) (ref program (+ 102794 i)))
        (loop (+ i 1))))
    (setf! row 15 (+ 48 (modulo time 10)))
    (setf! row 14 (+ 48 (modulo (quotient time 10) 10)))
    (setf! row 12 (+ 48 (modulo (quotient time 100) 10)))
    (setf! row 11 (+ 48 (modulo (quotient time 1000) 6)))
    (setf! row 9 (+ 48 (quotient time 6000)))))

;; Scenes without a visible panel still wait three walks per glyph,
;; including the terminator (0x18c45).
(define (panel-message-walks program index)
  (let loop ((pos (bitwise-and 16777215 (rom-u32 program (+ 104418 (* 4 index))))) (walks 3))
    (if (negative? (rom-i8 program pos)) walks (loop (+ pos 1) (+ walks 3)))))

;; 0x1966e replaces the glyph sequence without restarting its divider.
(define (start-panel-message! panel program index)
  (let ((entry (+ 104418 (* 4 index))))
    (setf! panel 'sequence (bitwise-and 16777215 (rom-u32 program entry)))
    (ref program (+ entry 3))))

;; 0x18e4c builds the countdown, 0xc824 can replace the sequence, and
;; 0x18c45 advances the leading glyphs after the complete object walk.
(define (update-grid-panel! panel program timer initial? radio elapsed)
  (let* ((old (ref panel 'row)) (row (make-bytevector 16 32))
         (index (quotient (+ (modulo timer 30) 2) 5))
         (message (cond (initial? 33) ((= timer 30) 49) ((and (zero? timer) (not (ref panel 'launched?))) 50) (else #f)))
         (remaining (- (ref panel 'remaining) 1)))
    (cond ((and radio (or (ref radio 'text) (ref panel 'scroll)))
           (scroll-grid-panel! panel program row (ref radio 'text)))
          (radio
           (write-lcd-time-page! program row elapsed))
          (else
           (let ((source (rom-u32 program (+ 102668 (* 4 index)))))
             (let loop ((offset 0))
               (when (< offset 14)
                 (setf! row (+ offset 2) (ref program (+ source offset)))
                 (loop (+ offset 1))))
             (setf! row 9 (+ 49 (quotient timer 30))))))
    (when (zero? timer) (setf! panel 'launched? #t))
    (setf! panel 'command (and message (start-panel-message! panel program message)))
    (let ((sequence (ref panel 'sequence)))
      (if (and sequence (positive? remaining))
          (begin
            (unless initial?
              (setf! row 0 (ref old 0))
              (setf! row 1 (ref old 1)))
            (setf! panel 'remaining remaining))
          (let* ((code (and sequence (rom-i8 program sequence)))
                 (active? (and code (not (negative? code))))
                 (pair (+ 101716 (* 2 (if active? code 0)))))
            (setf! row 0 (ref program pair))
            (setf! row 1 (ref program (+ pair 1)))
            (setf! panel 'sequence (and active? (+ sequence 1)))
            (setf! panel 'remaining 3))))
    (setf! panel 'row row)))

;; Shared r24+0x3f0, +0x3f2, +0x3f4 and the latched row at +0x3c0.
;; Supply the state at the first observed event. No timer frequency or
;; number of completed transfers between publications is assumed.
(define GridPanelBus (struct 'GridPanelBus '(refresh phase reset row)))
;; Ordered writes to 0xc0000c. A reset step has only one write.
;; #f instead of a pulse means the port was not written.
(define PanelPulse (struct 'PanelPulse '(value high)))

(define (panel-strobe value)
  (PanelPulse value (bitwise-ior value 8)))

;; 0x3f5d9 -> 0x18acf. An expired counter starts the reset sequence
;; instead of copying the row. Busy is sampled independently of phase.
(define (sample-grid-panels! bus publication busy?)
  (let ((refresh (signed-half (- (ref bus 'refresh) 1))) (phase (ref bus 'phase)))
    (setf! bus 'refresh refresh)
    (cond ((<= refresh 0)
           (setf! bus 'refresh 3600)
           (setf! bus 'reset 44)
           #f)
          (busy? #f)
          (else
           (setf! bus 'row (ref publication 'panel))
           (setf! bus 'phase 0)
           ;; 0x18ae0 tests the bit shifted out. 0x18a64 writes directly
           ;; without the lamp mask on this path.
           (and (odd? phase)
                (panel-strobe (if (= phase 3) 244 240)))))))

;; One call per 0x3f801, not per sprite publication. The first two
;; transfers are commands. The next 32 send high then low nibbles.
(define (grid-panel-timer! bus program lamps)
  (let ((reset (ref bus 'reset)) (phase (ref bus 'phase)))
    (define (data)
      (let ((row (ref bus 'row)))
        (when (eq? row 'unresolved) (error "Unresolved OutRunners LCD row"))
        (let ((byte (ref row (quotient (- phase 2) 2))))
          (- 240 (if (even? phase) (bitwise-and 240 byte) (* 16 (bitwise-and 15 byte)))))))
    (cond ((positive? reset)
           (let ((value (- 255 (ref program (+ 101773 reset)))))
             (setf! bus 'reset (- reset 1))
             (when (= reset 1) (setf! bus 'phase 34))
             (PanelPulse (bitwise-ior lamps value) #f)))
          ((>= phase 34) #f)
          (else
           (let* ((command (cond ((zero? phase) 116) ((= phase 1) 244) (else #f)))
                  (value (bitwise-ior lamps (or command (data)))))
             (setf! bus 'phase (+ phase 1))
             (panel-strobe value))))))
