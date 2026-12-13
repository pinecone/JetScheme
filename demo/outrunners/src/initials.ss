;; 0x21fc..0x220c falls through to input on the last rotation walk.
(define Initials
  (struct 'Initials '(angle motion repeat-delay armed? letters length rotations ticks result cue)))

(define (make-initials)
  (Initials 2688 0 0 #f (make-bytevector 4 0) 0 40 600 #f #f))

(define (initials-done? entry)
  (and (ref entry 'result) (zero? (ref entry 'ticks))))

(define (initials-selection entry)
  (quotient (modulo (+ (ref entry 'angle) 64) 4096) 128))

(define (rotate-initials! entry direction)
  (setf! entry 'angle (modulo (+ (ref entry 'angle) (* direction 32)) 4096)))

;; 0x220c..0x22b2: reversing the wheel during a four-step movement
;; backs it out. The repeat timer runs only when the motion ends.
(define (steer-initials! entry program input)
  (let ((motion (ref entry 'motion)) (wheel (ref input 'wheel)))
    (unless (zero? motion)
      (let* ((forward (if (positive? motion) 1 -1))
             (reverse? (if (positive? motion) (>= wheel 160) (< wheel 96)))
             (direction (if reverse? (- forward) forward))
             (remaining (if reverse? (- motion (* 4 forward)) motion)))
        (rotate-initials! entry direction)
        (setf! entry 'motion (- remaining direction))))
    (when (zero? (ref entry 'motion))
      (let* ((bin (quotient wheel 16))
             (rate (ref program (+ 12216 bin)))
             (buttons (bitwise-and (ref input 'pressed) 1536)))
        (cond
          ((and (zero? rate) (zero? buttons)) (setf! entry 'repeat-delay 1))
          ((and (zero? rate) (= buttons 1536)) #f)
          (else
           (let ((delay (- (ref entry 'repeat-delay) (if (zero? rate) 15 rate)))
                 (advance? (if (zero? rate) (= buttons 1024) (< bin 4))))
             (if (positive? delay)
                 (setf! entry 'repeat-delay delay)
                 (begin
                   (setf! entry 'repeat-delay 15)
                   (setf! entry 'motion (if advance? 4 -4)))))))))))

;; 0x23a3..0x23cf compares all four bytes, including NUL padding.
(define (finish-initials! entry program)
  (setf! entry 'ticks 60)
  (let ((letters (ref entry 'letters)))
    (setf! letters (ref entry 'length) 0)
    (let ((key (rom-u32 letters 0)))
      (let loop ((offset 12232))
        (let ((blocked (rom-u32 program offset)))
          (cond ((or (zero? key) (= key blocked)) (setf! entry 'result "---"))
                ((= blocked 4294967295)
                 (setf! entry 'result (rom-text letters 0 (ref entry 'length))))
                (else (loop (+ offset 4)))))))))

(define (choose-initial! entry program)
  (let ((choice (initials-selection entry))
        (index (ref entry 'length))
        (letters (ref entry 'letters)))
    (cond
      ((= choice 31) (finish-initials! entry program))
      ((= choice 30)
       (when (positive? index)
         (setf! letters index 0)
         (setf! entry 'length (- index 1))))
      (else
       (setf! entry 'cue (ref program (+ 12260 index)))
       (setf! letters index (if (= choice 29) 32 (ref program (+ 12108 choice))))
       (setf! entry 'length (+ index 1))
       (when (= index 2) (finish-initials! entry program))))))

;; 0x22dc..0x2301: a held pedal cannot select twice. Start and music
;; use press edges and share the pedal's release-to-arm state.
(define (tick-initials! entry program input)
  (setf! entry 'cue #f)
  (when (positive? (ref entry 'rotations))
    (rotate-initials! entry 1)
    (setf! entry 'rotations (- (ref entry 'rotations) 1)))
  (when (and (zero? (ref entry 'rotations)) (not (ref entry 'result)))
    (steer-initials! entry program input)
    (when (< (ref input 'accelerator) 64) (setf! entry 'armed? #t))
    (when (and (ref entry 'armed?)
               (or (>= (ref input 'accelerator) 192)
                   (not (zero? (bitwise-and (ref input 'pressed) 320)))))
      (setf! entry 'armed? #f)
      (choose-initial! entry program))
    (unless (ref entry 'result)
      (setf! entry 'ticks (- (ref entry 'ticks) 1))
      (when (zero? (ref entry 'ticks)) (finish-initials! entry program))))
  ;; 0x23d3 falls through to the first of 60 hold decrements as well.
  (when (and (ref entry 'result) (positive? (ref entry 'ticks)))
    (setf! entry 'ticks (- (ref entry 'ticks) 1)))
  (ref entry 'result))
