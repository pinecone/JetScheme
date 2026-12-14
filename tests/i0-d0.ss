;; Tests for i0 (GP shadow register) and d0 (unboxed_float) consumer opcodes:
;; ldk0, ldkd0, ldko0, ldkio0, stkv0, stko0, stkivd0, add0, mul0, StartI0, StartI0Imm.

(define PairBox (struct 'PairBox '(x y)))
(define AltBox  (struct 'AltBox  '(y x z)))
(define Node    (struct 'Node    '(next val)))

;; Helper to prevent constant folding where dynamic register values are needed.
(define (id x) x)

;; ---------------------------------------------------------------------------
;; 1. ldkd0: arithmetic/float (d0) -> ref key
;; ---------------------------------------------------------------------------

(define (test-ldkd0-containers)
  (let ((v  (vector 10 20 30 40 50))
        (bv (make-bytevector 256 0))
        (s  "abcdef")
        (t  (tuple 'zero 'one 'two 'three))
        (hm (hashmap 0 'h0 1 'h1 2 'h2 3 'h3))
        (hs (hashset 1 3 5)))
    ;; Fill bytevector with all 256 u8 values (exercises U8_ATOMS table 0..255).
    (let fill ((i 0))
      (when (< i 256)
        (setf! bv i i)
        (fill (+ i 1))))

    ;; Single-use addi/subi/min/band/ash -> ldkd0
    (let ((base (id 1)))
      ($check (= 20 (ref v (+ base 0))))
      ($check (= 30 (ref v (+ base 1))))
      ($check (= 10 (ref v (- base 1))))
      ($check (= 40 (ref v (min (+ base 5) 3))))
      ($check (= 20 (ref v (bitwise-and (+ base 4) 1))))
      ($check (= 30 (ref v (arithmetic-shift (+ base 3) -1)))))

    ;; Bytevector full 0..255 roundtrip via ldkd0
    (let check-bv ((i 0))
      (when (< i 256)
        ($check (= i (ref bv (+ i 0))))
        (check-bv (+ i 1))))

    ;; String, Tuple, HashMap, HashSet via ldkd0
    (let ((k (id 1)))
      ($check (char=? #\c (ref s (+ k 1))))
      ($check (eq? 'two (ref t (+ k 1))))
      ($check (eq? 'h2 (ref hm (+ k 1))))
      ($check (eq? #t (ref hs (+ k 2))))
      ($check (eq? #f (ref hs (+ k 1)))))

    ;; Multi-use float-chain Store* tail -> ldkd0 (idx must also survive in frame reg)
    (let ((a (id 1)) (b (id 2)))
      (let ((idx (+ a (* b 1))))
        ($check (= 40 (ref v idx)))
        ($check (= 3 idx))))

    ;; Polymorphic ldkd0 site switching across all receiver types
    (let ((poly-ref (lambda (obj base off) (ref obj (+ base off)))))
      ($check (= 30 (poly-ref v 1 1)))
      ($check (= 42 (poly-ref bv 40 2)))
      ($check (char=? #\d (poly-ref s 2 1)))
      ($check (eq? 'three (poly-ref t 1 2)))
      ($check (eq? 'h3 (poly-ref hm 1 2)))
      ($check (eq? #t (poly-ref hs 2 1)))
      ($check (= 50 (poly-ref v 2 2))))))

(test-ldkd0-containers)

;; ---------------------------------------------------------------------------
;; 2. ldk0: GP producer (i0) -> ref key (LUT / palette / indirect indexing)
;; ---------------------------------------------------------------------------

(define (test-ldk0)
  (let ((idx-v  (vector 2 0 3 1))
        (idx-bv (bytevector 3 1 2 0))
        (pal-v  (vector 'p0 'p1 'p2 'p3))
        (pal-bv (bytevector 10 20 30 40))
        (str    "WXYZ")
        (tup    (tuple 100 200 300 400))
        (sym-v  (vector 'x 'y))
        (box    (PairBox 11 22))
        (hm     (hashmap 'x 'found-x 'y 'found-y 10 'found-10))
        (hs     (hashset 'x 20)))

    ;; Chained ldk -> ldk0 -> ldk0
    ($check (eq? 'p2 (ref pal-v (ref idx-v (id 0)))))
    ($check (eq? 'p3 (ref pal-v (ref idx-bv (id 0)))))
    ($check (= 40 (ref pal-bv (ref idx-bv (id 0)))))
    ($check (= 20 (ref pal-bv (ref idx-v (id 3)))))
    ($check (char=? #\Z (ref str (ref idx-bv (id 0)))))
    ($check (= 300 (ref tup (ref idx-v (id 0)))))
    ($check (= 11 (ref box (ref sym-v (id 0)))))
    ($check (= 22 (ref box (ref sym-v (id 1)))))
    ($check (eq? 'found-x (ref hm (ref sym-v (id 0)))))
    ($check (eq? 'found-10 (ref hm (ref pal-bv (id 0)))))
    ($check (eq? #t (ref hs (ref pal-bv (id 1)))))
    ($check (eq? #f (ref hs (ref pal-bv (id 2)))))

    ;; Polymorphic ldk0 site switching receivers + SchemeStruct symbol cache misses
    (let ((poly-lut (lambda (dst src i) (ref dst (ref src i)))))
      ($check (eq? 'p2 (poly-lut pal-v idx-v 0)))
      ($check (= 40 (poly-lut pal-bv idx-bv 0)))
      ($check (char=? #\Y (poly-lut str idx-v 0)))
      ($check (= 200 (poly-lut tup idx-bv 1)))
      ($check (= 11 (poly-lut box sym-v 0)))
      ($check (= 22 (poly-lut box sym-v 1)))
      ($check (eq? 'found-y (poly-lut hm sym-v 1)))
      ($check (eq? #t (poly-lut hs sym-v 0))))))

(test-ldk0)

;; ---------------------------------------------------------------------------
;; 3. ldko0 & ldkio0: GP producer (i0) -> ref obj
;; ---------------------------------------------------------------------------

(define g-vec (vector 7 8 9))
(define g-bv  (bytevector 100 200 255))
(define g-box (PairBox 33 44))
(define g-hm  (hashmap 'k 999))

(define (test-ldko0-ldkio0)
  (let ((i (id 1))
        (k (id 'k))
        (n3 (Node #f 777)))
    (let ((n2 (Node n3 666)))
      (let ((n1 (Node n2 555)))
        ;; ldcb -> ldko0
        ($check (= 8 (ref g-vec i)))
        ($check (= 200 (ref g-bv i)))
        ($check (= 999 (ref g-hm k)))

        ;; ldcb -> ldkio0
        ($check (= 33 (ref g-box 'x)))
        ($check (= 44 (ref g-box 'y)))

        ;; Chained ldki -> ldkio0 -> ldkio0
        ($check (= 777 (ref (ref (ref n1 'next) 'next) 'val)))
        ($check (= 666 (ref (ref n1 'next) 'val)))

        ;; Polymorphic ldkio0 switching struct types (PairBox <-> AltBox)
        (let ((holder (vector (PairBox 1 2) (AltBox 20 10 30))))
          (let ((get-x (lambda (idx) (ref (ref holder idx) 'x))))
            ($check (= 1 (get-x 0)))
            ($check (= 10 (get-x 1)))
            ($check (= 1 (get-x 0)))))))))

(test-ldko0-ldkio0)

;; ---------------------------------------------------------------------------
;; 4. stkv0 & stko0: GP producer (i0) -> setf! val / obj (including GC growth)
;; ---------------------------------------------------------------------------

(define g-out-v  (vector 0 0 0 0))
(define g-out-bv (bytevector 0 0 0 0))
(define g-out-hm (hashmap))
(define g-out-hs (hashset))

(define (test-stkv0-stko0)
  (let ((src-v  (vector 11 22 33 44))
        (src-bv (bytevector 0 127 255 42))
        (dst-v  (vector 0 0 0 0))
        (dst-bv (bytevector 0 0 0 0))
        (box    (PairBox 0 0))
        (hm     (hashmap))
        (hs     (hashset)))
    ;; ldk -> stkv0
    (let loop ((i 0))
      (when (< i 4)
        (setf! dst-v i (ref src-v i))
        (setf! dst-bv i (ref src-bv i))
        (loop (+ i 1))))
    ($check (equal? dst-v '#(11 22 33 44)))
    ($check (= 0 (ref dst-bv 0)))
    ($check (= 127 (ref dst-bv 1)))
    ($check (= 255 (ref dst-bv 2)))
    ($check (= 42 (ref dst-bv 3)))

    ;; ldi -> stkv0 & ldcb -> stko0
    (let ((idx (id 2)) (val (id 88)))
      (setf! g-out-v idx val)
      (setf! g-out-bv idx val)
      ($check (= 88 (ref g-out-v 2)))
      ($check (= 88 (ref g-out-bv 2))))

    ;; Polymorphic stkv0 across Vec, ByteVector, SchemeStruct, HashMap
    (let ((poly-set (lambda (dst key src src-i) (setf! dst key (ref src src-i)))))
      (poly-set dst-v 0 src-v 3)
      (poly-set dst-bv 0 src-bv 2)
      (poly-set box 'x src-v 1)
      (poly-set hm 'a src-v 2)
      ($check (= 44 (ref dst-v 0)))
      ($check (= 255 (ref dst-bv 0)))
      ($check (= 22 (ref box 'x)))
      ($check (= 33 (ref hm 'a))))

    ;; HashMap & HashSet growth (alloc/GC inside stkv0 and stko0 op_store_slow)
    (let grow ((i 0))
      (when (< i 200)
        (let ((v (ref src-v (bitwise-and i 3))))
          (setf! g-out-hm i v))
        (setf! g-out-hs i #t)
        (setf! hm i (ref src-v (bitwise-and i 3)))
        (setf! hs i #t)
        (grow (+ i 1))))
    ($check (= 11 (ref g-out-hm 0)))
    ($check (= 44 (ref g-out-hm 199)))
    ($check (eq? #t (ref g-out-hs 199)))
    ($check (= 44 (ref hm 199)))
    ($check (eq? #t (ref hs 199)))))

(test-stkv0-stko0)

;; ---------------------------------------------------------------------------
;; 5. stkivd0: float-chain Store* (d0) -> stki val (effect + value position)
;; ---------------------------------------------------------------------------

(define (test-stkivd0)
  (let ((p  (PairBox 1.0 2.0))
        (q  (AltBox 3.0 4.0 5.0))
        (v  (vector 0.0 0.0))
        (bv (bytevector 0 0))
        (hm (hashmap)))
    ;; Statement position: addf/subf/mulf -> stkivd0
    (let ((a (id 3.0)) (b (id 4.0)) (c (id 2.0)))
      (setf! p 'x (+ a (* b c)))
      (setf! p 'y (- (* a b) c))
      (setf! v 0 (+ a (* b c)))
      (setf! bv 1 (+ a (* b c)))
      ($check (= 11.0 (ref p 'x)))
      ($check (= 10.0 (ref p 'y)))
      ($check (= 11.0 (ref v 0)))
      ($check (= 11 (ref bv 1))))

    ;; Value position: return value of setf! must match stored float
    (let ((a (id 5.0)) (b (id 6.0)))
      (let ((ret (setf! p 'x (+ a (* b 2.0)))))
        ($check (= 17.0 ret))
        ($check (= 17.0 (ref p 'x)))))

    ;; Polymorphic stkivd0 switching struct types + HashMap insert/grow
    (let ((poly-stki (lambda (obj a b) (setf! obj 'x (+ a (* b 3.0))))))
      (poly-stki p 1.0 2.0)
      (poly-stki q 1.0 2.0)
      (poly-stki hm 2.0 3.0)
      ($check (= 7.0 (ref p 'x)))
      ($check (= 7.0 (ref q 'x)))
      ($check (= 11.0 (ref hm 'x))))))

(test-stkivd0)

;; ---------------------------------------------------------------------------
;; 6. add0 & mul0: GP producer (i0) -> add/mul rhs
;; ---------------------------------------------------------------------------

(define (test-add0-mul0)
  (let ((v  (vector 3 5 -7 0.5))
        (bv (bytevector 2 4 10 255))
        (p  (PairBox 6 8))
        (a  (id 10))
        (i0 (id 0))
        (i1 (id 1))
        (i2 (id 2))
        (i3 (id 3)))
    (let ((r0 (+ a (ref v i0)))
          (r1 (+ a (ref v i2)))
          (r2 (+ a (ref v i3)))
          (r3 (+ a (ref bv i3)))
          (r4 (+ a (ref p 'x)))
          (m0 (* a (ref v i1)))
          (m1 (* a (ref v i2)))
          (m2 (* a (ref v i3)))
          (m3 (* a (ref bv i3)))
          (m4 (* a (ref p 'y))))
      ($check (= 13 r0))
      ($check (= 3 r1))
      ($check (= 10.5 r2))
      ($check (= 265 r3))
      ($check (= 16 r4))
      ($check (= 50 m0))
      ($check (= -70 m1))
      ($check (= 5.0 m2))
      ($check (= 2550 m3))
      ($check (= 80 m4)))))

(test-add0-mul0)

;; ---------------------------------------------------------------------------
;; 7. StartI0 & StartI0Imm on op_unboxed_float
;; ---------------------------------------------------------------------------

(define (test-float-start-i0)
  (let ((v  (vector 4.0 9.0 16.0 25.0))
        (bv (bytevector 3 7 15 255))
        (k  (id 2.0))
        (m  (id 1.0)))
    ;; StartI0: ldk -> mulf/addf/subf/divf/minf/maxf -> chain
    ($check (= 13.0 (+ (* (ref v (id 0)) k) 5.0)))
    ($check (= 10.0 (- (+ (ref v (id 1)) k) m)))
    ($check (= 7.0  (+ (- (ref v (id 1)) k) 0.0)))
    ($check (= 9.0  (+ (/ (ref v (id 2)) k) m)))
    ($check (= 5.0  (+ (min (ref v (id 0)) 3.0) k)))
    ($check (= 11.0 (+ (max (ref v (id 1)) 3.0) k)))

    ;; StartI0Imm: ldk -> mulf/ashf/bandf (prepared immediate) -> chain
    ($check (= 1025.0 (+ (* (ref v (id 0)) 256.0) m)))
    ($check (= 29.0   (+ (arithmetic-shift (ref bv (id 1)) 2) m)))
    ($check (= 4.0    (+ (arithmetic-shift (ref bv (id 2)) -2) m)))
    ($check (= 8.0    (+ (bitwise-and (ref bv (id 3)) 7) m)))

    ;; StartI0 unary: ldk -> sqrtf/floorf/ceilf/roundf/truncf -> chain
    ($check (= 5.0 (+ (sqrt (ref v (id 1))) k)))
    ($check (= 5.0 (+ (floor (ref v (id 0))) m)))
    ($check (= 5.0 (+ (ceiling (ref v (id 0))) m)))
    ($check (= 5.0 (+ (round (ref v (id 0))) m)))
    ($check (= 5.0 (+ (truncate (ref v (id 0))) m)))))

(test-float-start-i0)

;; ---------------------------------------------------------------------------
;; 8. bn0: GP producer (i0) -> conditional branch
;; ---------------------------------------------------------------------------

(define g-flag #t)

(define (test-bn0)
  (let ((v   (vector #t #f 0 '() "nonempty"))
        (box (PairBox #t #f)))
    ;; ldk -> bn0 (truthy: #t, 0, '(), "nonempty"; falsy: #f)
    ($check (eq? 'yes (if (ref v (id 0)) 'yes 'no)))
    ($check (eq? 'no  (if (ref v (id 1)) 'yes 'no)))
    ($check (eq? 'yes (if (ref v (id 2)) 'yes 'no)))
    ($check (eq? 'yes (if (ref v (id 3)) 'yes 'no)))
    ($check (eq? 'yes (if (ref v (id 4)) 'yes 'no)))

    ;; ldki -> bn0
    ($check (eq? 'yes (if (ref box 'x) 'yes 'no)))
    ($check (eq? 'no  (if (ref box 'y) 'yes 'no)))

    ;; ldcb -> bn0
    ($check (eq? 'yes (if g-flag 'yes 'no)))
    (set! g-flag #f)
    ($check (eq? 'no  (if g-flag 'yes 'no)))
    (set! g-flag #t)

    ;; cmp -> bn0 (multi-use cmp result so it isn't fused to bcmp)
    (let ((a (id 3)) (b (id 3)) (c (id 4)))
      (let ((eq1 (= a b)))
        ($check (eq? 'same (if eq1 'same 'diff)))
        ($check (eq? #t eq1)))
      (let ((eq2 (= a c)))
        ($check (eq? 'diff (if eq2 'same 'diff)))
        ($check (eq? #f eq2))))))

(test-bn0)
