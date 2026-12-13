;; 0x120b1. The title, race and initials scenes each own their seed.
(define (cabinet-random seed)
  (let* ((state (if (zero? (modulo seed 65536)) (bitwise-xor seed 711800411) seed))
         (product (modulo (* state 41) 4294967296)) (low (modulo product 65536)))
    (+ low (* 65536 (modulo (+ low (quotient product 65536)) 65536)))))

(define (scenery-random! scenery mask)
  (let ((seed (cabinet-random (ref scenery 'seed))))
    (setf! scenery 'seed seed)
    (bitwise-and (arithmetic-shift seed -16) mask)))

;; 0x147f9: use the received car, not the road writer. A body without
;; wheel attachments (0x9b37) suspends even the return from the high view.
(define (advance-fork-camera! event program car samples radio)
  (let* ((number (ref car 'number)) (slot (* 2 number))
         (body (- (ref car 'body) (rom-u16 program (+ 41032 slot))))
         (distance (ref car 'distance)) (first (ref event 'first))
         (phase (ref event 'phase)) (pitch (ref samples 'fork-pitch))
         (step (rom-u16 program (+ 84192 slot))) (back (rom-u16 program (+ 84208 slot))))
    (cond ((and (<= 0 body 115) (zero? (ref program (+ 41144 body)))) #t)
          ((eq? phase 'new)
           (when (>= distance first) (setf! event 'phase 'rise)) #t)
          ((eq? phase 'rise)
           (let ((limit (- 480 (rom-u16 program (+ 69182 slot)))))
             (setf! samples 'fork-pitch (min limit (+ pitch step)))
             (setf! samples 'fork-distance (- (ref samples 'fork-distance) back))
             (when (>= (+ pitch step) limit)
               (setf! event 'phase 'hold)
               (when radio (setf! radio 'fork? #t))))
           #t)
          ((and (eq? phase 'hold) (< distance (+ first 224))) #t)
          ((> pitch step)
           (setf! event 'phase 'lower)
           (setf! samples 'fork-pitch (- pitch step))
           (setf! samples 'fork-distance (+ (ref samples 'fork-distance) back)) #t)
          (else
           (setf! samples 'fork-pitch 0)
           (setf! samples 'fork-distance 0) #f))))

;; 0x14780: the crossing count changes on the received fork request
;; (0x10207), before the connector is selected, and at the goal (0x7499).
(define (advance-crossing! event program crossing sound)
  (let ((phase (ref event 'phase)))
    (cond ((eq? phase 'new)
           (setf! event 'phase crossing)
           (setf! event 'source 84187)
           (setf! event 'remaining (ref program 84187)) #t)
          ((not (= phase crossing))
           (enqueue-sound-command! sound 36) #f)
          (else
           (when (positive? (ref event 'remaining))
             (setf! event 'remaining (- (ref event 'remaining) 1))
             (when (zero? (ref event 'remaining))
               (let ((at (ref event 'source)))
                 (enqueue-sound-command! sound (ref program (+ at 1)))
                 (setf! event 'source (+ at 2))
                 (setf! event 'remaining (ref program (+ at 2))))))
           #t))))

;; 0x13499 uses a distance interval relative to the driver on creation,
;; not the section-relative position in the scenery record.
(define (advance-ambient! scenery event distance sound)
  (cond ((eq? (ref event 'phase) 'new)
         (setf! event 'phase 'playing)
         (setf! event 'first (+ distance (ref event 'source)))
         (enqueue-sound-command! sound 81) #t)
        ((>= distance (ref event 'first)) #f)
        (else
         (when (zero? (ref event 'remaining))
           (setf! event 'remaining (+ 15 (scenery-random! scenery 63))))
         (setf! event 'remaining (- (ref event 'remaining) 1))
         (when (zero? (ref event 'remaining)) (enqueue-sound-command! sound 81)) #t)))

(define (advance-scenery-events! cabinet)
  (let* ((scenery (ref cabinet 'scenery)) (program (ref (ref cabinet 'roms) 'program))
         (sound (ref cabinet 'sound)) (samples (ref cabinet 'samples))
         (car (ref (ref cabinet 'received) 'car)) (distance (ref (ref cabinet 'position) 'course-distance)))
    (define (advance! event)
      (let ((callback (ref event 'callback)))
        ;; 0xcaf9..0xcb0a: the radio reads the last section header the
        ;; car has crossed, not the destination selected at the fork.
        (cond ((= callback 51935)
               (if (< distance (ref event 'first)) #t
                   (begin
                     (setf! scenery 'stage (ref (ref (ref cabinet 'window) 'section) 'stage))
                     #f)))
              ((= callback 83961) (or (not car) (advance-fork-camera! event program car samples (ref cabinet 'radio))))
              ((= callback 83840)
               (advance-crossing! event program (if (ref (ref cabinet 'goal) 'centiseconds) 6
                                                   (ref cabinet 'received-fork)) sound))
              ((= callback 79001) (advance-ambient! scenery event distance sound))
              ((= callback 79092) (enqueue-sound-command! sound 35) #f)
              (else (error "Unknown OutRunners scenery event")))))
    (setf! scenery 'events (filter advance! (ref scenery 'events)))))
