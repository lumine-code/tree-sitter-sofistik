function median(values) {
  const sorted = [...values].sort((left, right) => left - right);
  return sorted[Math.floor(sorted.length / 2)];
}

function measurePair(measureBatch, small, large, smallRepetitions, largeRepetitions) {
  // Warm both shapes before calibrating. Separate small/large phases can
  // compare different Wasm tiers or CPU load instead of the input sizes.
  for (let round = 0; round < 3; round++) {
    measureBatch(small, smallRepetitions);
    measureBatch(large, largeRepetitions);
  }
  const smallWarm = measureBatch(small, smallRepetitions);
  const largeWarm = measureBatch(large, largeRepetitions);
  // Scale both workloads together so each sample spans at least roughly
  // 40 ms without changing the ratio of input work or the acceptance bound.
  const multiplier = Math.max(1, Math.ceil(40 / Math.min(smallWarm, largeWarm)));
  const pairs = [];
  for (let round = 0; round < 9; round++) {
    let smallMs, largeMs;
    if (round % 2 === 0) {
      smallMs = measureBatch(small, smallRepetitions * multiplier);
      largeMs = measureBatch(large, largeRepetitions * multiplier);
    } else {
      largeMs = measureBatch(large, largeRepetitions * multiplier);
      smallMs = measureBatch(small, smallRepetitions * multiplier);
    }
    pairs.push({ smallMs, largeMs });
  }
  return {
    ratio: median(pairs.map(({ smallMs, largeMs }) => largeMs / smallMs)),
    smallMs: median(pairs.map(({ smallMs }) => smallMs)),
    largeMs: median(pairs.map(({ largeMs }) => largeMs)),
  };
}

module.exports = { measurePair };
