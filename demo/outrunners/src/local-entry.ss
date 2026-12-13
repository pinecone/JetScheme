(include "grid-cabinet.ss")
(include "selection.ss")

;; Single-player local admission (ID 0, nobody joins on the other seat).
;; One local copy at 0x6ca per 30 Hz walk. A request here means
;; 0x8bd actually reached 0xe124, not merely that Start was pressed.
(define LocalEntry (struct 'LocalEntry '(roms choice admitted? announcement? remaining lists phase scene idle? join-time)))
(define LocalChoice
  (struct 'LocalChoice '(stage mixer clock delay lock pedal? turn repeat angle car transmission)))

(define (make-local-choice)
  (LocalChoice 'idle (MixerFade 0 0 0) 0 0 0 #f 0 0 0 #f 0))

(define (make-local-entry roms lists phase)
  (LocalEntry roms (make-local-choice) #f #f 0 lists phase #f #f (rom-u16 (ref roms 'program) 59520)))

;; The live port has no second seat. Do not advertise an open entry
;; window or hold the confirmed player for a peer that cannot join.
(define (make-solo-entry art)
  (let ((entry (make-local-entry (ref art 'roms) (make-grid-lists) 1)))
    (setf! entry 'join-time 0)
    (setf! entry 'scene (make-selection art))
    entry))

;; 0xdc72..0xdd17: ID 0 scans its own request, announces ID 0 with
;; timer 600 (0xe880), acknowledges on the next copy without decrement,
;; then counts 600 down to 0 because nobody joins to cap it at 40.
(define (advance-admission! entry)
  (let ((admitted? (ref entry 'admitted?)) (announcement? (ref entry 'announcement?))
        (choice (ref entry 'choice)) (remaining (ref entry 'remaining)))
    (cond (announcement?
           ;; 0xdd89..0xddd4 publishes the one-member list [0].
           (setf! entry 'admitted? #t)
           (setf! entry 'announcement? #f))
          ((and admitted? (zero? remaining)) #f)
          ((= remaining 1) (setf! entry 'remaining 0))
          ((and (not admitted?) (not (eq? 'idle (ref choice 'stage))))
           (setf! entry 'announcement? #t)
           (setf! entry 'remaining (ref entry 'join-time)))
          ((positive? remaining)
           (setf! entry 'remaining (- remaining 1))))))

(define (entry-faded? choice)
  (zero? (ref (ref choice 'mixer) 'step)))

;; 0x6500: pedal edges during the lockout are consumed, not deferred.
(define (confirm-choice! choice input)
  (let ((accelerator (ref input 'accelerator)) (held? (ref choice 'pedal?)))
    (when (positive? (ref choice 'lock)) (setf! choice 'lock (- (ref choice 'lock) 1)))
    (cond ((< accelerator 64) (setf! choice 'pedal? #f))
          ((>= accelerator 192) (setf! choice 'pedal? #t)))
    (and (zero? (ref choice 'lock))
         (or (and (not held?) (ref choice 'pedal?))
             (positive? (bitwise-and (ref input 'pressed) 64))))))

;; 0x54c6..0x555d. A held direction reloads the signed turn counter at
;; the end of a step. Crossing the opposite threshold reverses mid-step.
(define (turn-choice! program choice wheel)
  (let ((turn (ref choice 'turn)) (band (quotient wheel 32)))
    (unless (zero? turn)
      (let* ((forward (if (positive? turn) 1 -1))
             (reverse? (if (positive? turn) (>= wheel 160) (< wheel 96)))
             (direction (if reverse? (- forward) forward))
             (remaining (if reverse? (- turn (* 16 forward)) turn)))
        (setf! choice 'turn (- remaining direction))
        (setf! choice 'angle (modulo (+ (ref choice 'angle) (* 32 direction)) 4096))))
    (when (zero? (ref choice 'turn))
      (let ((repeat (- (ref choice 'repeat) (ref program (+ 28680 band)))))
        (if (positive? repeat)
            (setf! choice 'repeat repeat)
            (begin
              (setf! choice 'repeat 15)
              (setf! choice 'turn (if (< band 4) 16 -16))))))
    (setf! choice 'car (quotient (modulo (+ (ref choice 'angle) 256) 4096) 512))))

;; 0x560f waits for the 600-tick joining window to close. +0x5c is sent
;; after that, and 0x561e checks received +0x5c on the following copy.
(define (publish-choice! choice closed?)
  (setf! choice 'stage (if closed? 'ready 'waiting)))

(define (advance-choice! choice program admitted? input busy? closed? ready?)
  (let ((stage (ref choice 'stage)))
    (when (and (not (eq? stage 'idle)) (not (eq? stage 'joining)) (not (eq? stage 'setup)))
      (setf! choice 'clock (modulo (- (ref choice 'clock) 1) 65536)))
    (cond ((eq? stage 'idle) #f)
          ((eq? stage 'joining)
           (when (and admitted? (entry-faded? choice)) (setf! choice 'stage 'setup)))
          ((eq? stage 'setup)
           ;; 0x31b9 appends 0x529c, which runs on this walk.
           (setf! choice 'mixer (read-mixer-fade program 72106))
           (setf! choice 'clock (- (rom-u16 program 21151) 1))
           (setf! choice 'stage 'loading))
          ((eq? stage 'loading)
           (unless busy?
             ;; 0x53e6: slot 0 default car at 0x6c1c is 2.
             (let ((car (ref program 27676)))
               (setf! choice 'car car)
               (setf! choice 'angle (* car 512))
               (setf! choice 'repeat 1)
               (setf! choice 'lock 30)
               (setf! choice 'delay 29)
               (setf! choice 'stage 'intro)
               (confirm-choice! choice input))))
          ((or (eq? stage 'intro) (eq? stage 'slide))
           (confirm-choice! choice input)
           (setf! choice 'delay (- (ref choice 'delay) 1))
           (when (zero? (ref choice 'delay))
             (if (eq? stage 'intro)
                 (begin (setf! choice 'stage 'slide) (setf! choice 'delay 12))
                 (setf! choice 'stage 'car))))
          ((eq? stage 'car)
           (unless (zero? (ref choice 'clock)) (turn-choice! program choice (ref input 'wheel)))
           (when (or (zero? (ref choice 'clock)) (confirm-choice! choice input))
             (setf! choice 'clock (max 180 (signed-half (ref choice 'clock))))
             (setf! choice 'lock 30)
             (setf! choice 'stage 'transmission)))
          ((eq? stage 'transmission)
           (unless (zero? (ref choice 'clock))
             (setf! choice 'transmission (ref program (+ 28688 (quotient (ref input 'wheel) 32)))))
           (when (or (zero? (ref choice 'clock)) (confirm-choice! choice input))
             (publish-choice! choice closed?)))
          ((eq? stage 'waiting) (when closed? (publish-choice! choice #t)))
          ((eq? stage 'ready)
           (when ready?
             ;; 0x5626 falls through to the first decrement at 0x5633.
             (setf! choice 'delay 59)
             (setf! choice 'stage 'leaving)))
          ((eq? stage 'leaving)
           (setf! choice 'delay (- (ref choice 'delay) 1))
           (when (zero? (ref choice 'delay)) (setf! choice 'stage 'fade)))
          ((eq? stage 'fade)
           (setf! choice 'mixer (read-mixer-fade program 72102))
           (setf! choice 'stage 'fading)))))

;; The local copy and input sampling happen only on VBLANK A's walk.
(define (walk-local-entry! entry request? input busy?)
  (when (local-grid-ready? entry) (error "OutRunners choice already complete"))
  (let* ((program (ref (ref entry 'roms) 'program)) (choice (ref entry 'choice))
         (closed? (and (ref entry 'admitted?) (zero? (ref entry 'remaining))))
         (previous (ref choice 'stage)) (old-angle (ref choice 'angle)) (old-car (ref choice 'car))
         (scene (ref entry 'scene)) (ready? (eq? previous 'ready)))
    (advance-admission! entry)
    (if (and request? (eq? 'idle (ref choice 'stage)))
        (begin
          (setf! choice 'mixer (read-mixer-fade program 72102))
          (setf! choice 'stage 'joining))
        (advance-choice! choice program (ref entry 'admitted?) input busy? closed? ready?))
    (when (eq? (ref choice 'stage) 'transmission)
      ;; 0x5664: a confirmation between stops settles on the rounded car.
      (let* ((angle (ref choice 'angle)) (target (* 512 (ref choice 'car)))
             (delta (- (modulo (+ (- target angle) 2048) 4096) 2048)))
        (setf! choice 'angle (modulo (+ angle (max -32 (min 32 delta))) 4096))))
    (let* ((pair (and scene (not (eq? previous 'idle)) (not (eq? previous 'joining))
                      (step-selection! scene (ref entry 'roms) choice previous old-angle old-car)))
           (root (publish-walk-lists! (ref entry 'lists) (and pair (car pair)) (and pair (cdr pair)))))
      (when scene (setf! scene 'batches root)))))

(define (entry-interrupt! entry request? input busy?)
  (let ((idle? (ref entry 'idle?)) (scene (ref entry 'scene)))
    (if idle?
        (let ((root (publish-idle-lists! (ref entry 'lists))))
          (when scene (setf! scene 'batches root))
          (advance-mixer-fade! (ref (ref entry 'choice) 'mixer)))
        (walk-local-entry! entry request? input busy?))
    (setf! entry 'idle? (not idle?))
    (setf! entry 'phase (modulo (+ (ref entry 'phase) 1) 4))
    (and idle? (local-grid-ready? entry))))

(define (advance-local-entry! entry request? input busy?)
  (entry-interrupt! entry request? input busy?)
  (entry-interrupt! entry #f input #f))

(define (local-grid-ready? entry)
  (let ((choice (ref entry 'choice)))
    (and (eq? (ref choice 'stage) 'fading) (entry-faded? choice))))

;; The last selector VBLANK already published its lists. Preserve
;; their flag and contents, the next row phase and camera cursor.
(define (resume-local-grid entry renderer window cursor limit adjustment)
  (unless (local-grid-ready? entry) (error "OutRunners choice still active"))
  (let* ((choice (ref entry 'choice)) (transmission (ref choice 'transmission))
         ;; 0x5cdd subtracts 16 from 224 until zero. 0x5d55 adds ten
         ;; signed steps of 16 before the final fade completes.
         (scroll (BackgroundScroll (if (zero? transmission) -160 160) 0)))
    (make-grid-cabinet (ref entry 'roms) renderer window (ref choice 'car) transmission
                       cursor limit scroll scroll (ref entry 'lists) (ref entry 'phase) adjustment)))
