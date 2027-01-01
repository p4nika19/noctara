'use strict';
// The IPC protocol of the protected-playback helper, defined once in protocol.json (Noctara's C++ side reads the
// same file). Messages are single-line JSON objects with a "type"; validate() checks them against the definition.
const definition = require('./protocol.json');

const VERSION = definition.version;

const compiled = {};
for (const direction of ['toHelper', 'fromHelper']) {
  const byType = {};
  for (const [msgType, fields] of Object.entries(definition[direction])) {
    byType[msgType] = Object.entries(fields).map(([name, spec]) => {
      const optional = spec.endsWith('?');
      return { name, type: optional ? spec.slice(0, -1) : spec, optional };
    });
  }
  compiled[direction] = byType;
}

function validate(direction, message) {
  if (message === null || typeof message !== 'object' || Array.isArray(message)) {
    return 'not an object';
  }
  const fields = compiled[direction][message.type];
  if (fields === undefined) {
    return `unknown message type ${JSON.stringify(message.type)}`;
  }
  for (let i = 0; i < fields.length; ++i) {
    const { name, type, optional } = fields[i];
    const value = message[name];
    if (value === undefined) {
      if (!optional) return `${message.type}: missing ${name}`;
      continue;
    }
    const actual = Array.isArray(value) ? 'array' : value === null ? 'null' : typeof value;
    if (actual !== type) return `${message.type}: ${name} must be a ${type}`;
  }
  return null;
}

module.exports = { VERSION, validate, definition };
