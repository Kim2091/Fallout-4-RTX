"""Shared paths. GLASS_DATA is the game's Data folder (read only); GLASS_OUT holds the pickles and tables."""
import sys, os
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'light_placement'))
sys.dont_write_bytecode = True
import game_data as gd
DATA = os.environ.get('GLASS_DATA', 'C:/Games/Fallout 4/Data')
OUT = os.environ.get('GLASS_OUT', os.path.join(HERE, 'out'))
os.makedirs(OUT, exist_ok=True)
