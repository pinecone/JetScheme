(include "roms.ss")
(include "assignments.ss")

;; Service text uses byte offsets within the text page. Each glyph occupies
;; two bytes. The optional high-bit prefix is not part of the glyph run.
(define ServiceRun (struct 'ServiceRun '(address prefix glyphs)))
(define AssignmentPanel (struct 'AssignmentPanel '(labels cursors switches)))

(define (read-service-runs program start end)
  (let ((runs (vector)))
    (let loop ((pos start))
      (cond
        ((= pos end) runs)
        ((> (+ pos 3) end) (error "Truncated service text header"))
        (else
         (let* ((address (rom-u16 program pos))
                (first (ref program (+ pos 2)))
                (prefix (and (>= first 128) first))
                (base (+ pos (if prefix 3 2))))
           (let scan ((index base))
             (cond
               ((>= index end) (error "Unterminated service text"))
               ((zero? (ref program index))
                (vector-push! runs (ServiceRun address prefix (bytevector-copy program base index)))
                (loop (+ index 1)))
               (else (scan (+ index 1)))))))))))

(define (assignment-panel program)
  ;; Japan 0x1ded4..0x1dfa7: static text. At 0x1dfaa there are ten
  ;; cursor offsets, followed at 0x1dfc0 by two pairs of text pointers.
  (let ((labels (read-service-runs program 122580 122792))
        (cursors (make-vector 10 0))
        (switches (make-vector 4 #f)))
    (let loop ((row 0))
      (when (< row 10)
        (setf! cursors row (rom-u16 program (+ 122794 (* 2 row))))
        (loop (+ row 1))))
    (let loop ((index 0))
      (when (< index 4)
        (let ((address (rom-u32 program (+ 122816 (* 4 index)))))
          (unless (and (>= address 122832) (<= address 122856))
            (error "Invalid assignment switch text pointer"))
          (let ((runs (read-service-runs program address (+ address 6))))
            (setf! switches index (ref runs 0))))
        (loop (+ index 1))))
    (AssignmentPanel labels cursors switches)))

;; The drawing routine at 0x1de14 masks each stored switch byte with 1
;; before indexing its pair of text pointers. Keep the ROM glyph order.
(define (assignment-switch-runs panel settings draw-run!)
  (let ((switches (ref panel 'switches)))
    (draw-run! (ref switches (if (ref settings 'wheel-reaction) 1 0)))
    (draw-run! (ref switches (if (ref settings 'advertise-sound) 3 2)))))

(define (draw-assignment-panel! panel settings row draw-run! highlight! draw-time! draw-cursor!)
  (let ((labels (ref panel 'labels))
        (times (ref settings 'time-adjustments)))
    (let loop ((index 0))
      (when (< index (vector-length labels))
        (draw-run! (ref labels index))
        (loop (+ index 1))))
    ;; Japan 0x1dd5e: two cells per difficulty step. The selected
    ;; cells retain the low nine glyph bits and take attribute 0x6400.
    (let loop ((cells (* 2 (ref settings 'difficulty))) (address 62376))
      (when (> cells 0)
        (highlight! address 511 25600)
        (loop (- cells 1) (+ address 2))))
    ;; Japan 0x1dd97: six rows starting at 0x31f538, 0x80 bytes apart.
    (let loop ((stage 0) (address 62776))
      (when (< stage 6)
        (draw-time! address (time-adjustment-label (ref times stage)))
        (loop (+ stage 1) (+ address 128))))
    (assignment-switch-runs panel settings draw-run!)
    (draw-cursor! (ref (ref panel 'cursors) row))))
